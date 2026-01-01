# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6 kernel arguments by raw pointer-table slot (requests R1 / R2 answered; ktabx rawmask / raw[]; docs/BACKEND.md S6 "argument ABI").

Argument word j (load_push_constant at byte 4 * j) = u(2 * first_raw_slot + j): two 32-bit words per slot, low word first, first_raw_slot = max(2, highest buffer slot + 1),
at most 6 raw slots (slots 2..7). The json carries cfg.rawmask and, per seed, `raw` = {slot: lo | hi << 32} exactly as a kernel-table entry's raw[]. The interpreter loads the
pointer table the way agx_ktab_slot_qword does (raw value verbatim, u(2k) = low, u(2k+1) = high).
k27 = register-only form (op606 moves), k28 = uniform source operands (the form of ktabx kernel 224), k29 = all twelve words.
"""
import re

import pytest

from test_s6_common import SCRATCH, agx3c_bin, check_kernel, compile_k, run_bin, run_seed, setup  # noqa: F401
from tools.agx3c.interp import lastuse, textasm


@pytest.mark.parametrize("name,nargs,mask", [("k27", 8, 0x3c), ("k28", 4, 0xc), ("k29", 12, 0xfc)])
def test_argument_kernels_match_their_references(agx3c_bin, name, nargs, mask):
    text, d, r = compile_k(agx3c_bin, name, seeds=24)
    assert text is not None, r.stdout + r.stderr
    assert d["cfg"]["rawmask"] == mask and d["s6"]["arg_words"] == nargs and d["info"]["frame_words"] == 0 and "frame" not in d["cfg"]
    assert d["cfg"]["nbuf"] == 2 + (nargs + 1) // 2
    assert d["shape_hardware_proven"] is False and "not hardware-proven" in d["shape_note"]
    n = check_kernel(text, d)
    assert lastuse.lint(textasm.load(text)) == []
    print("\n%s: %d argument words in raw slots 2..%d, %d (seed, word) pairs equal on the strict interpreter" % (name, nargs, 1 + (nargs + 1) // 2, n))


def test_two_words_per_slot_low_word_first(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k29", seeds=6)
    for sd in d["seeds"]:
        assert sorted(int(k) for k in sd["raw"]) == [2, 3, 4, 5, 6, 7]
        for q in range(6):
            assert sd["raw"][str(2 + q)] == sd["args"][2 * q] | sd["args"][2 * q + 1] << 32
        m, k = setup(textasm.load(text), d, sd)
        for j in range(12):                                  # argument word j is uniform word 4 + j
            assert m.U[4 + j] == sd["args"][j]
    # the top-level entry (seed 0) has the same fields
    assert d["raw"] == d["seeds"][0]["raw"] and d["args"] == d["seeds"][0]["args"]


def test_k29_uses_all_six_raw_slots_and_nothing_beyond(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k29", seeds=2)
    us = sorted({int(m.group(1)) for m in re.finditer(r"op606 R\d+, #0x0, U(\d+)/4, #0x0", text)})
    assert us == list(range(4, 16))                           # u4 .. u15 = slots 2..7
    assert "U16" not in text


def test_register_form_moves_every_argument_by_op606_and_has_no_uniform_alu_source(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k27", seeds=2)
    assert "op606" in text
    assert not re.search(r"^op(11082|11756|11079|11757|12592|443|14496|17880|15312|17166)\b[^;\n]*U\d+/4", text, re.M)


def test_uniform_source_form_is_used_only_for_two_argument_sources(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k28", seeds=2)
    assert re.search(r"^op11082 R\d+, #0x0, U4/4, #0x0, U6/4, #0x0$", text, re.M)          # a0 + a2 (the shape of kernel 224)
    assert re.search(r"^op11756 R\d+, #0x0, U4/4, #0x0, U6/4, #0x0, #0x0$", text, re.M)    # a0 * a2
    assert re.search(r"^op11082 R\d+, #0x0, U5/4, #0x0, U7/4, #0x0$", text, re.M)          # a1 + a3 (the high words, as in 224)
    assert d["s6"]["args_uniform_source"] is True and "uniform register as a SOURCE operand" in d["shape_note"]
    assert "op606" not in text                                                              # every argument read is a uniform source here
    # the command-line flag does the same for any kernel; k27 has two argument-only pairs (a0 + a1, a5 * a6) and nothing else changes
    t27, d27, r27 = compile_k(agx3c_bin, "k27", "--args-uniform-src", seeds=6)
    assert d27["s6"]["args_uniform_source"] is True
    assert re.search(r"^op11082 R\d+, #0x0, U4/4, #0x0, U5/4, #0x0$", t27, re.M)     # a5 * a6 is fused into an imad (single use), which has no uniform form: it stays on registers
    assert not re.search(r"^op(443|14496|17880|12592|11757|11079|15312|17166)\b[^\n]*U\d", t27, re.M)       # no uniform source on any other id, ever
    assert "op606" in t27                                                                 # the remaining argument reads go through the register move
    check_kernel(t27, d27)


def test_raw_slots_come_after_the_buffers(agx3c_bin):
    """a kernel with buffers in slots 0..3 puts its arguments in slots 4.. (u8..)"""
    text, d, r = compile_k(agx3c_bin, "k30", seeds=6)
    assert text is not None, r.stdout + r.stderr
    assert d["s6"]["arg_first_slot"] == 4 and d["cfg"]["rawmask"] == 0x10 and d["cfg"]["nbuf"] == 5
    assert {int(k) for k in d["seeds"][0]["raw"]} == {4} and "U8/4" in text and "U9/4" in text
    check_kernel(text, d)


def rows(binary):
    r = run_bin(binary, "unsupported-s6")
    assert r.returncode == 0, r.stderr
    return [[f.strip() for f in ln.split("|", 2)] for ln in r.stdout.splitlines()]


def test_refusals_of_argument_kernels_are_clean(agx3c_bin):
    rs = rows(agx3c_bin)
    assert [r[0] for r in rs] == ["u6_args13", "u6_args_sub", "u6_args_slots", "u6_args_dyn"]
    for name, expected, actual in rs:
        assert actual.startswith("unsupported: ") and expected in actual, (name, actual)


def test_s5_old_refusal_of_kernel_inputs_and_ubo_text_changed_but_still_refuses(agx3c_bin):
    rs = {r[0]: r[2] for r in rows(agx3c_bin)}
    assert "non-constant offset" in rs["u6_args_dyn"]


def test_arguments_do_not_change_kernels_without_them(agx3c_bin):
    """a kernel without arguments has no rawmask / args fields and the S5 json shape"""
    text, d, r = compile_k(agx3c_bin, "k13", seeds=2)
    assert "rawmask" not in d["cfg"] and "args" not in d and "s6" not in d and "op606" not in text

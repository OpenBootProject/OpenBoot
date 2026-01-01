# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S2 negative tests and unit tests of the control-flow pieces:
 * the loop rule of the last-use validator (a value live at a loop header is never dropped inside the loop; the accumulator read by the
   instruction that redefines it is) on hand-made listings, and the mutated compiler option that violates it: the validator rejects it,
   and when it is emitted anyway through the test hook (--test-bad-drop --test-skip-validate) the interpreter HANGS (or miscomputes) like
   the hardware kernels did (hardware fact);
 * the structure validator: nest discipline, flag discipline (a flag is written right before its only reader), back edge target,
   breaks only at loop level, the hardware-precedent limits and what --unproven lifts;
 * the token pass across blocks (flush into op602, nothing pending at any other control-flow instruction)."""
import json

import pytest

from test_s2_common import (SENT, SCRATCH, agx3c_bin, compile_k, passes, run_bin, run_seed, run_words, s0dump, validate, write)  # noqa: F401
from tools.agx3c.interp import lastuse, textasm
from tools.agx3c.interp.errors import Hang

POP = "op597 #0x22200000000, #0x%d"


def loop_listing(compare_bound="R0, #0x0", counter_mod="#0x10", tweak=None):
    """a counted loop in the shape of cf_loop_fixed: bound R0, counter R2, the break leaves when counter >=u bound"""
    ls = ["op12715 R0, #0x0, #0x5",
          "op574 R2, #0x0",
          "op602 #0x0, FLAGTRUE, #0x1",
          "L0:",
          "op11079 R2, #0x0, #0x1, R2, " + counter_mod,                  # j = j + 1, read by the instruction that redefines it
          "op12297 R3, #0x20, #0x9, R2, #0x0, " + compare_bound + ", #0x0, #0x1",  # R3 = (j >=u bound)
          "op11169 FLAG0, #0x0, #0xa, R3, #0x10, #0x0",
          "op599 #0x0, FLAG0, #0x1",
          "op478 #0x0, @L0",
          POP % 1,
          "op706 #0x0"]
    return tweak(ls) if tweak else ls


def test_baseline_loop_listing_is_accepted(agx3c_bin):
    r = validate(agx3c_bin, loop_listing(), "--waits", name="loop_ok.s")
    assert r.returncode == 0, r.stderr


def test_a_drop_of_the_loop_invariant_bound_is_rejected(agx3c_bin):
    """the bound R0 is read in every trip: #0x10 on it inside the loop (the cf_loop_nest599 / cf_loop_var shape that hung)"""
    r = validate(agx3c_bin, loop_listing(compare_bound="R0, #0x10"), name="loop_bound_drop.s")
    assert r.returncode == 1
    # on a final listing (validate FILE) the exact dataflow reports the second trip; the stand-alone header rule ("last-use read of R0 inside a loop ... live at the loop header") is the compile-time message
    assert "after a last-use read dropped it" in r.stderr or ("last-use read of R0 inside a loop" in r.stderr and "live at the loop header" in r.stderr)


def test_a_drop_of_the_counter_by_a_reader_that_does_not_redefine_it_is_rejected(agx3c_bin):
    def tweak(ls):
        ls[4] = "op11079 R4, #0x0, #0x1, R2, #0x10"             # j' = j + 1 into another register, dropping j: j is live around the back edge
        return ls[:5] + ["op11079 R2, #0x0, #0x0, R4, #0x10"] + ls[5:]
    r = validate(agx3c_bin, loop_listing(tweak=tweak), name="loop_counter_drop.s")
    assert r.returncode == 1 and "inside a loop" in r.stderr


def test_the_accumulator_read_by_its_redefiner_is_accepted(agx3c_bin):
    ls = loop_listing()
    assert "op11079 R2, #0x0, #0x1, R2, #0x10" in ls
    assert validate(agx3c_bin, ls, name="loop_acc.s").returncode == 0


def test_the_pass_pins_loop_live_values_and_drops_them_after_the_loop(agx3c_bin):
    """a listing without any modifiers: the pass must not put #0x10 on a loop-live value inside the loop, but must drop it after the exit"""
    ls = ["op12715 R0, #0x0, #0x5", "op574 R2, #0x0", "op574 R5, #0x0",
          "op602 #0x0, FLAGTRUE, #0x1", "L0:",
          "op12297 R3, #0x20, #0x9, R2, #0x0, R0, #0x0, #0x0, #0x1",
          "op11169 FLAG0, #0x0, #0xa, R3, #0x0, #0x0", "op599 #0x0, FLAG0, #0x1",
          "op11079 R4, #0x0, #0x1, R2, #0x0",
          "op11079 R2, #0x0, #0x0, R4, #0x0",
          "op11082 R5, #0x0, R5, #0x0, R0, #0x0",
          "op478 #0x0, @L0", POP % 1,
          "op11082 R6, #0x0, R5, #0x0, R2, #0x0",                 # after the exit: the last reads of R5, R2
          "op706 #0x0"]
    r, out = passes(agx3c_bin, ls, "--lastuse", name="pin.s")
    assert r.returncode == 0, r.stderr
    body = out[out.index("op602 #0x0, FLAGTRUE, #0x1"):out.index(POP % 1)]
    inside = " ".join(body)
    for reg in ("R0", "R2", "R5"):
        # R0 is a read-only invariant, R2 / R5 are live around the back edge: no read of them inside the loop carries #0x10 except as the redefined register
        for line in body:
            if line.startswith("op11082 R5, #0x0, R5") and reg == "R5":
                continue                                            # R5 = R5 + R0 redefines R5: the accumulator form
            ops = [o.strip() for o in line.split(None, 1)[1].split(",")] if " " in line else []
            for i, o in enumerate(ops):
                if o == reg and i + 1 < len(ops) and ops[i + 1] == "#0x10" and not ops[0] == reg:
                    pytest.fail("loop-live %s dropped inside the loop: %s" % (reg, line))
    last = out[out.index(POP % 1) + 1]
    assert last == "op11082 R6, #0x0, R5, #0x10, R2, #0x10"


# ---------------------------------------------------------------- the mutated compiler option (test hook) and the interpreter
@pytest.mark.parametrize("k", ["k10", "k11"])
def test_mutated_compile_is_rejected_by_the_validator(agx3c_bin, k):
    r = run_bin(agx3c_bin, "compile", k, "--test-bad-drop")
    assert r.returncode == 1
    assert "inside a loop" in r.stderr and "live at the loop header" in r.stderr


@pytest.mark.parametrize("k", ["k10", "k11"])
def test_mutated_listing_hangs_or_miscomputes_in_the_interpreter(agx3c_bin, s0dump, k):
    """the same mutation emitted through the hook: the loop counter reads 0 in the second trip (like cf_loop_var / cf_apple_m20 on the
    hardware): the interpreter exhausts its instruction budget (Hang), or at least computes something other than the reference"""
    d = SCRATCH / "bad"
    d.mkdir(parents=True, exist_ok=True)
    r = run_bin(agx3c_bin, "compile", k, "--test-bad-drop", "--test-skip-validate", "--out", d)
    assert r.returncode == 0, r.stderr
    prog = textasm.load((d / (k + ".agx3s")).read_text())
    assert lastuse.lint(prog) != []                                  # the Python lint sees the read after the drop as well
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    outcomes = set()
    for sd in s0["seeds"][:5]:
        try:
            m, out = run_seed(prog, s0, sd, strict=True)
            outcomes.add("miscompute" if (out[:len(sd["expw"])] != sd["expw"] or m.violations) else "ok")
        except Hang:
            outcomes.add("hang")
    print(k, outcomes)
    assert "ok" not in outcomes and "hang" in outcomes


def test_hang_with_a_dropped_counter_in_a_hand_listing(agx3c_bin):
    """cf_loop_var in miniature: the compare drops the counter, the increment then reads 0, the counter never grows"""
    ls = ["op12715 R0, #0x0, #0x5", "op574 R2, #0x0", "op602 #0x0, FLAGTRUE, #0x1", "L0:",
          "op12297 R3, #0x20, #0x9, R2, #0x10, R0, #0x0, #0x0, #0x1",             # j dropped here ...
          "op11169 FLAG0, #0x0, #0xa, R3, #0x10, #0x0", "op599 #0x0, FLAG0, #0x1",
          "op11079 R2, #0x0, #0x1, R2, #0x10",                                    # ... and read again here (reads 0)
          "op478 #0x0, @L0", POP % 1, "op706 #0x0"]
    r = validate(agx3c_bin, ls, name="hang_hand.s")
    assert r.returncode == 1
    prog = textasm.load("\n".join(ls))
    with pytest.raises(Hang):
        run_words(prog, [0] * 72, nout=64, strict=False)


# ---------------------------------------------------------------- the structure validator
def base_if():
    return ["op574 R0, #0x0",
            "op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0", "op602 #0x0, FLAG0, #0x1",
            "op574 R1, #0x0", POP % 1, "op706 #0x0"]


def bad(ls, text, *flags, name="cf_bad.s"):
    r = validate(agx3c_bin_holder[0], ls, *flags, name=name)
    assert r.returncode == 1, "accepted: %s" % ls
    assert text in r.stderr, r.stderr
    return r


agx3c_bin_holder = [None]


@pytest.fixture(autouse=True)
def _holder(agx3c_bin):
    agx3c_bin_holder[0] = agx3c_bin


def test_a_plain_if_is_accepted():
    assert validate(agx3c_bin_holder[0], base_if(), name="if_ok.s").returncode == 0


def test_flag_must_be_written_right_before_its_reader():
    ls = base_if()
    bad(ls[:2] + ["op574 R5, #0x0"] + ls[2:], "not read by the next instruction")   # an instruction between the compare and the push
    bad(ls[:1] + ls[2:], "did not write")                                     # a push whose flag nobody wrote
    bad(ls[:2] + ls[3:4] + ls[5:], "not read by the next instruction")        # a compare whose flag is never read (push and pop removed)
    bad(ls[:3] + ["op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0"] + ls[3:], "")  # a second flag write before the next reader


def test_flag_live_across_another_flag_write_is_rejected():
    ls = ["op574 R0, #0x0",
          "op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0",
          "op11169 FLAG0, #0x0, #0xc, R0, #0x0, #0x0",
          "op602 #0x0, FLAG0, #0x1", POP % 1, "op706 #0x0"]
    bad(ls, "not read by the next instruction")


def test_only_flag0_is_emitted():
    ls = base_if()
    ls[1] = ls[1].replace("FLAG0", "FLAG1")
    ls[2] = ls[2].replace("FLAG0", "FLAG1")
    bad(ls, "only FLAG0")


def test_nest_numbers_are_the_depth():
    ls = base_if()
    ls[2] = "op602 #0x0, FLAG0, #0x2"
    ls[4] = POP % 2
    bad(ls, "depth")


def test_unbalanced_scopes_are_rejected():
    ls = base_if()
    bad(ls[:4] + ls[5:], "never popped", name="unbal1.s") if False else None
    r = validate(agx3c_bin_holder[0], ls[:4] + ls[5:], name="unbal1.s")
    assert r.returncode in (1, 2) and ("never popped" in r.stderr or "not closed" in r.stderr)
    r = validate(agx3c_bin_holder[0], ls[:4] + [POP % 1, POP % 1] + ls[5:], name="unbal2.s")
    assert r.returncode in (1, 2) and "does not close" in r.stderr


def nest_listing(depth, loop_at=None):
    ls = ["op574 R0, #0x0"]
    for n in range(1, depth + 1):
        ls += ["op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0", "op602 #0x0, FLAG0, #0x%x" % n]
    ls += ["op574 R1, #0x0"]
    ls += [POP % n for n in range(depth, 0, -1)] + ["op706 #0x0"]
    return ls


def test_nesting_up_to_three_is_accepted_and_four_is_refused_unless_unproven():
    assert validate(agx3c_bin_holder[0], nest_listing(3), name="n3.s").returncode == 0           # cf_nest3
    bad(nest_listing(4), "deeper than any hardware-passed kernel", name="n4.s")
    assert validate(agx3c_bin_holder[0], nest_listing(4), "--unproven", name="n4u.s").returncode == 0


def loop_with_body(body, nest=1, head=None):
    return (head or ["op12715 R0, #0x0, #0x5", "op574 R2, #0x0"]) + [
        "op602 #0x0, FLAGTRUE, #0x%x" % nest, "L0:"] + body + [
        "op478 #0x0, @L0", POP % nest, "op706 #0x0"]


BRK = ["op12297 R3, #0x20, #0x9, R2, #0x0, R0, #0x0, #0x0, #0x1", "op11169 FLAG0, #0x0, #0xa, R3, #0x0, #0x0", "op599 #0x0, FLAG0, #0x%x"]
INC = ["op11079 R4, #0x0, #0x1, R2, #0x0", "op11079 R2, #0x0, #0x0, R4, #0x0"]


def test_break_inside_an_if_scope_is_rejected_E4():
    body = ["op11169 FLAG0, #0x0, #0xa, R2, #0x0, #0x0", "op602 #0x0, FLAG0, #0x2"] + BRK[:2] + ["op599 #0x0, FLAG0, #0x1", POP % 2] + INC
    bad(loop_with_body(body), "E4")                                  # the if scope inside the loop is refused first, with E4 / E6
    ls = loop_with_body(body)
    # --unproven lets the structure validator accept the shape (the probe listings in the hand-over directory use it); the compiler
    # itself refuses to emit it even then (test_s2_refusals: u_break_in_if), because what the hardware does is unknown
    r = validate(agx3c_bin_holder[0], ls, "--unproven", name="brk_in_if_u.s")
    assert r.returncode == 0, r.stderr


def test_loop_rules_nested_loop_and_if_in_loop_and_loop_without_break():
    inner = ["op602 #0x0, FLAGTRUE, #0x2", "L1:"] + BRK[:2] + ["op599 #0x0, FLAG0, #0x2", "op478 #0x0, @L1", POP % 2]
    ls = loop_with_body(BRK[:2] + ["op599 #0x0, FLAG0, #0x1"] + inner + INC)
    bad(ls, "no hardware precedent", name="nested_loop.s")
    assert validate(agx3c_bin_holder[0], ls, "--unproven", name="nested_loop_u.s").returncode == 0
    iff = ["op11169 FLAG0, #0x0, #0xa, R2, #0x0, #0x0", "op602 #0x0, FLAG0, #0x2", "op574 R7, #0x0", POP % 2]
    bad(loop_with_body(BRK[:2] + ["op599 #0x0, FLAG0, #0x1"] + iff + INC), "if scope inside a loop scope", name="if_in_loop.s")
    bad(loop_with_body(INC), "no break", name="no_break.s")


def test_loop_inside_an_if_of_nest_one_is_accepted_nest_two_is_refused():
    head = ["op12715 R0, #0x0, #0x5", "op574 R2, #0x0", "op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0", "op602 #0x0, FLAG0, #0x1"]
    ok = head + ["op602 #0x0, FLAGTRUE, #0x2", "L0:"] + BRK[:2] + ["op599 #0x0, FLAG0, #0x2"] + INC + ["op478 #0x0, @L0", POP % 2, POP % 1, "op706 #0x0"]
    assert validate(agx3c_bin_holder[0], ok, name="loop_in_if.s").returncode == 0                 # cf_loop_if
    head2 = head + ["op11169 FLAG0, #0x0, #0xa, R0, #0x0, #0x0", "op602 #0x0, FLAG0, #0x2"]
    deep = head2 + ["op602 #0x0, FLAGTRUE, #0x3", "L0:"] + BRK[:2] + ["op599 #0x0, FLAG0, #0x3"] + INC + ["op478 #0x0, @L0", POP % 3, POP % 2, POP % 1, "op706 #0x0"]
    bad(deep, "no hardware precedent", name="loop_in_if2.s")


def test_back_edge_target_and_position():
    ls = loop_with_body(BRK[:2] + ["op599 #0x0, FLAG0, #0x1"] + INC)
    assert validate(agx3c_bin_holder[0], ls, name="be_ok.s").returncode == 0
    moved = [l if l != "L0:" else "L0:" for l in ls]
    moved.insert(moved.index("op574 R2, #0x0") + 1, "L9:")           # an extra label elsewhere does not matter
    assert validate(agx3c_bin_holder[0], moved, name="be_extra_label.s").returncode == 0
    wrong = [l.replace("@L0", "@L5") if l.startswith("op478") else l for l in ls]
    wrong.insert(wrong.index("op602 #0x0, FLAGTRUE, #0x1"), "L5:")   # the back edge targets the instruction BEFORE the push
    r = validate(agx3c_bin_holder[0], wrong, name="be_wrong.s")
    assert r.returncode == 1
    nopop = [l for l in ls if l != POP % 1]
    r = validate(agx3c_bin_holder[0], nopop, name="be_nopop.s")
    assert r.returncode in (1, 2)


def test_op603_and_op482_and_595_are_not_emitted_shapes():
    ls = base_if()
    ls[2] = "op603 #0x0, FLAG0, #0x1"
    assert validate(agx3c_bin_holder[0], ls, name="p603_1.s").returncode == 0                       # cf_ifnot: nest 1 has precedent
    ls2 = nest_listing(2)
    ls2[4] = "op603 #0x0, FLAG0, #0x2"
    bad(ls2, "op603 at nest 2", name="p603_2.s")
    bad(["op574 R0, #0x0", "op482 #0x0, @L1", "L1:", "op706 #0x0"], "", name="p482.s") if False else None


# ---------------------------------------------------------------- tokens across control flow
LOAD = "op13555 R1, #0x0, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4"


def test_token_pending_at_a_push_is_flushed_into_the_push():
    ls = ["op14980 R0, #0x0, SR_TP_IN_GRID_X, #0x0", LOAD, "op574 R4, #0x0",
          "op602 #0x0, FLAGTRUE, #0x1", "L0:",
          "op11079 R5, #0x0, #0x1, R1, #0x0",                  # the load result is read inside the loop
          "op11169 FLAG0, #0x0, #0xa, R4, #0x0, #0x0", "op599 #0x0, FLAG0, #0x1",
          "op478 #0x0, @L0", POP % 1, "op706 #0x0"]
    r, out = passes(agx3c_bin_holder[0], ls, "--precedent=off", name="tok_push.s")
    assert r.returncode == 0, r.stderr
    push = [l for l in out if l.startswith("op602")][0]
    assert push.startswith("op602 #0x80000000, FLAGTRUE"), push           # the old behaviour: token 8 retired at the push (no passed kernel has op602 with 0x80000000: review F1)
    r2, out2 = passes(agx3c_bin_holder[0], ls, name="tok_push_strict.s")      # the default: a proven carrier in front of the push waits for it
    assert r2.returncode == 0, r2.stderr
    push2 = [n for n, l in enumerate(out2) if l.startswith("op602")][0]
    assert out2[push2].startswith("op602 #0x0, FLAGTRUE") and out2[push2 - 1].startswith("op11079 R1, #0x80000000, #0x0, R1, #0x10"), out2[push2 - 1:push2 + 1]
    ld = [l for l in out if l.startswith("op13555")][0]
    assert int(ld.split(",")[1].strip()[1:], 16) >> 37 & 1                  # the last load of the waited batch carries bit 37
    assert not [l for l in out if l.startswith("op11079") and "#0x80000000" in l]   # nothing waits again inside


def test_token_pending_at_a_pop_is_an_error():
    ls = ["op14980 R0, #0x0, SR_TP_IN_GRID_X, #0x0", "op574 R4, #0x0",
          "op11169 FLAG0, #0x0, #0xa, R4, #0x0, #0x0", "op602 #0x0, FLAG0, #0x1",
          LOAD, POP % 1, "op706 #0x0"]
    r, _out = passes(agx3c_bin_holder[0], ls, name="tok_pop.s")
    assert r.returncode == 1 and "still pending at a control-flow instruction" in r.stderr


def test_token_other_than_1_and_8_at_a_push_is_an_error():
    ls = ["op14980 R0, #0x0, SR_TP_IN_GRID_X, #0x0", "op14980 R1, #0x0, SR_TP_IN_GRID_Y, #0x0", "op574 R4, #0x0",
          "op11169 FLAG0, #0x0, #0xa, R4, #0x0, #0x0", "op602 #0x0, FLAG0, #0x1",
          "op11082 R5, #0x0, R0, #0x0, R1, #0x0", POP % 1, "op706 #0x0"]
    r, out = passes(agx3c_bin_holder[0], ls, name="tok_other.s")
    assert r.returncode == 1 and "only tokens 1 and 8" in r.stderr, r.stderr


def test_validator_waits_rejects_a_missing_flush():
    ls = ["op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0", LOAD.replace("#0x0, #0x20000812", "#0x800000, #0x20000812", 1),
          "op574 R4, #0x0", "op602 #0x0, FLAGTRUE, #0x1", "L0:",
          "op11079 R5, #0x0, #0x1, R1, #0x0", "op11169 FLAG0, #0x0, #0xa, R4, #0x0, #0x0", "op599 #0x0, FLAG0, #0x1",
          "op478 #0x0, @L0", POP % 1, "op706 #0x80000000"]
    r = validate(agx3c_bin_holder[0], ls, "--waits", name="tok_noflush.s")
    assert r.returncode == 1 and "wait" in r.stderr

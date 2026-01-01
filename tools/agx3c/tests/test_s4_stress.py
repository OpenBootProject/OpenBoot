# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S4: stress kernels (be/agx3c_s4.c, interpreter only) and the negative tests of the allocation validator.

Stress: a chain of 300 values with at most 8 live; 120 values live at once compile, 130 fail with the clean error (and the boundary: 123 fit in exactly
R0..R125, 124 do not); a loop with 6 phis incl. a swap and a rotation; an if / else with five values live across it; a loop with if-converted ifs inside.
Their expected words come from the S0 NIR evaluator (not from the allocator); the listings run on the strict interpreter.
Negative: `agx3c ra-validate` on hand-made allocations (syntax v7@R3 = value 7 in R3): two live values in one register, a phi web in two registers, R126, a
value read before it is defined, pair / quad misalignment and overlap; `validate` for the loop rule (a drop of a loop-live value)."""
import pytest

from test_s2_validators import loop_listing
from test_s4_common import agx3c_bin, compile_any, lines_of, mismatch, run_bin, stats, write  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

MSG = "out of registers (spilling is stage S6)"


def run_all_seeds(binary, name, seeds=24):
    text, d, r = compile_any(binary, "s4", name, seeds=seeds)
    assert r.returncode == 0, r.stdout + r.stderr
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    for sd in d["seeds"]:
        bad = mismatch(prog, d, sd)
        assert bad is None, "%s seed %d: %s" % (name, sd["seed"], bad)
    return text, d, r


def test_s01_chain_of_300_values_needs_few_registers(agx3c_bin):
    text, d, r = run_all_seeds(agx3c_bin, "s01")
    n, regs = stats(agx3c_bin, "s4", "s01")
    assert n >= 300 and regs <= 9, (n, regs)             # at most 8 live (+ one transient)
    t = run_bin(agx3c_bin, "s4", "s01", "--ra-policy=trivial")
    assert MSG not in t.stdout and "register pressure" in t.stdout        # the S1 allocation cannot do it: 300+ values


def test_s02_120_live_values_compile_and_run(agx3c_bin):
    run_all_seeds(agx3c_bin, "s02", seeds=6)
    n, regs = stats(agx3c_bin, "s4", "s02")
    assert 120 <= regs <= 126


def test_s03_130_live_values_fail_cleanly(agx3c_bin):
    r = run_bin(agx3c_bin, "s4", "s03", "--no-spill")          # S6: with spilling (the default) it compiles: tests/test_s6_spill.py
    assert r.returncode == 1 and MSG in r.stdout, r.stdout + r.stderr
    assert "130" in r.stdout or "13" in r.stdout and "only 126 are usable" in r.stdout
    assert "Segmentation" not in r.stderr and "Assertion" not in r.stderr


def test_boundary_123_fit_in_exactly_r0_to_r125_and_124_do_not(agx3c_bin):
    text, d, r = run_all_seeds(agx3c_bin, "s07", seeds=6)
    assert "R125" in text and "R126" not in text
    r = run_bin(agx3c_bin, "s4", "s08", "--no-spill")
    assert r.returncode == 1 and MSG in r.stdout


def test_s04_loop_with_six_phis_swap_and_rotation(agx3c_bin):
    text, d, r = run_all_seeds(agx3c_bin, "s04")
    n, regs = stats(agx3c_bin, "s4", "s04")
    n0, regs0 = stats(agx3c_bin, "s4", "s04", "--ra-policy=trivial")
    assert regs < regs0 and n < n0, ((n, regs), (n0, regs0))
    # six phis, 3 + 1 + 1 of them in cycles: the swap and the rotation keep copies, everything else is coalesced away
    import re
    copies = [re.match(r"op11079 (R\d+), #0x0, #0x0, (R\d+)", ln).groups() for ln in text.splitlines() if re.match(r"op11079 R\d+, #0x0, #0x0, R\d+", ln)]
    real = [c for c in copies if c[0] != c[1]]                      # `R6 = R6` copies carry the wait of a load that defines the phi's initial value
    assert 2 <= len(real) <= 8, copies


def test_s05_if_else_with_values_live_across(agx3c_bin):
    text, d, r = run_all_seeds(agx3c_bin, "s05")
    n, regs = stats(agx3c_bin, "s4", "s05")
    assert regs <= 12


def test_s06_loop_with_if_converted_ifs_and_live_across_values(agx3c_bin):
    run_all_seeds(agx3c_bin, "s06")


@pytest.mark.parametrize("policy", ["corpus"])
def test_stress_kernels_under_the_corpus_policy(agx3c_bin, policy):
    for name in ("s01", "s04", "s05", "s06"):
        text, d, r = compile_any(agx3c_bin, "s4", name, "--ra-policy=" + policy, seeds=8)
        assert r.returncode == 0, r.stdout
        prog = textasm.load(text)
        for sd in d["seeds"]:
            assert mismatch(prog, d, sd) is None


# ---------------------------------------------------------------- validator negatives
def ra_validate(binary, ls, name="ra.s"):
    return run_bin(binary, "ra-validate", write(name, lines_of(*ls)))


GOOD = ["op12715 v0@R3, #0x0, #0x1",
        "op12715 v1@R4, #0x0, #0x2",
        "op11082 v2@R3, #0x0, v0@R3, #0x10, v1@R4, #0x10",        # v0 and v1 die here, v2 may take R3: allowed (the hardware convention)
        "op706 #0x0"]


def test_baseline_allocation_is_accepted(agx3c_bin):
    r = ra_validate(agx3c_bin, GOOD)
    assert r.returncode == 0 and "valid" in r.stdout, r.stderr


def test_two_live_values_in_one_register_are_rejected(agx3c_bin):
    ls = ["op12715 v0@R3, #0x0, #0x1",
          "op12715 v1@R3, #0x0, #0x2",                             # v0 is still needed below
          "op11082 v2@R4, #0x0, v0@R3, #0x10, v1@R3, #0x10",
          "op706 #0x0"]
    r = ra_validate(agx3c_bin, ls)
    assert r.returncode == 1 and "two live values in one register" in r.stderr and "v1" in r.stderr and "v0" in r.stderr


def test_a_phi_web_in_two_registers_is_rejected(agx3c_bin):
    ls = ["op12715 v0@R3, #0x0, #0x1",
          "op11079 v1@R4, #0x0, #0x1, v0@R5, #0x10",               # v0 is in R3 at its definition and R5 here
          "op706 #0x0"]
    r = ra_validate(agx3c_bin, ls)
    assert r.returncode == 1 and "one register" in r.stderr and "v0" in r.stderr


def test_a_use_of_r126_is_rejected(agx3c_bin):
    for reg in (126, 127, 200):
        ls = ["op12715 v0@R%d, #0x0, #0x1" % reg, "op706 #0x0"]
        r = ra_validate(agx3c_bin, ls)
        assert r.returncode == 1 and "R%d is not a usable register" % reg in r.stderr
    # in the text convention (register number = value) the same listing is rejected by the older validator as well
    p = write("r126.s", lines_of("op12715 R126, #0x0, #0x1", "op706 #0x0"))
    assert run_bin(agx3c_bin, "validate", p).returncode == 1


def test_a_value_read_before_it_is_defined_is_rejected(agx3c_bin):
    ls = ["op11082 v2@R4, #0x0, v0@R3, #0x10, v0@R3, #0x10", "op706 #0x0"]
    r = ra_validate(agx3c_bin, ls)
    assert r.returncode == 1 and "before it is defined" in r.stderr


def test_pairs_and_quads_must_be_even_aligned_and_must_not_overlap(agx3c_bin):
    base = ["class 0 pair", "class 1 quad", "class 3 half"]
    ok = base + ["op12715 v0@R2, #0x0, #0x1",                       # pair R2..R3
                 "op12715 v1@R4, #0x0, #0x2",                       # quad R4..R7
                 "op12715 v2@R8, #0x0, #0x3",
                 "op11082 v4@R9, #0x0, v0@R2, #0x10, v1@R4, #0x10",
                 "op11082 v5@R10, #0x0, v2@R8, #0x10, v4@R9, #0x10",
                 "op706 #0x0"]
    r = ra_validate(agx3c_bin, ok, "cls_ok.s")
    assert r.returncode == 0, r.stderr
    odd = list(ok)
    odd[3] = "op12715 v0@R3, #0x0, #0x1"                          # a pair at an odd register
    r = ra_validate(agx3c_bin, odd, "cls_odd.s")
    assert r.returncode == 1 and "not aligned" in r.stderr
    over = list(ok)
    over[4] = "op12715 v1@R6, #0x0, #0x2"                         # quad R6..R9 hits v2 (R8) which is live together
    over[6] = "op11082 v4@R12, #0x0, v0@R2, #0x10, v1@R6, #0x10"
    over[7] = "op11082 v5@R10, #0x0, v2@R8, #0x10, v4@R12, #0x10"
    r = ra_validate(agx3c_bin, over, "cls_over.s")
    assert r.returncode == 1 and "two live values in one register" in r.stderr
    quad_odd = list(ok)
    quad_odd[4] = "op12715 v1@R5, #0x0, #0x2"
    assert ra_validate(agx3c_bin, quad_odd, "cls_qodd.s").returncode == 1


def test_classes_through_the_allocator(agx3c_bin):
    """`ra FILE` with class directives: pairs / quads get even registers, nothing overlaps, and the result passes the validator (ra runs it)"""
    ls = ["class 10 pair", "class 11 quad", "class 12 pair",
          "op12715 R10, #0x0, #0x1",
          "op12715 R11, #0x0, #0x2",
          "op12715 R12, #0x0, #0x3",
          "op12715 R13, #0x0, #0x4",
          "op12715 R14, #0x0, #0x5",
          "op11082 R15, #0x0, R10, #0x0, R11, #0x0",
          "op11082 R16, #0x0, R12, #0x0, R13, #0x0",
          "op11082 R17, #0x0, R14, #0x0, R15, #0x0",
          "op11082 R18, #0x0, R16, #0x0, R17, #0x0",
          "op11082 R19, #0x0, R10, #0x0, R11, #0x0",
          "op11082 R19, #0x0, R12, #0x0, R19, #0x0",
          "op706 #0x0"]
    r = run_bin(agx3c_bin, "ra", write("cls_ra.s", lines_of(*ls)))
    assert r.returncode == 0, r.stderr
    out = [ln for ln in r.stdout.splitlines() if ln.startswith("op12715")]
    reg = [int(ln.split()[1][1:-1]) for ln in out]                 # destinations of v10 .. v14
    assert reg[0] % 2 == 0 and reg[1] % 2 == 0 and reg[2] % 2 == 0           # pair, quad, pair
    spans = [(reg[0], 2), (reg[1], 4), (reg[2], 2)]
    for i in range(3):
        for j in range(i + 1, 3):
            a, b = spans[i], spans[j]
            assert a[0] + a[1] <= b[0] or b[0] + b[1] <= a[0], spans


def test_a_drop_of_a_loop_live_value_is_rejected(agx3c_bin):
    r = run_bin(agx3c_bin, "validate", write("loop_drop.s", lines_of(*loop_listing(compare_bound="R0, #0x10"))))
    # fix pass 1: on a final listing the exact dataflow reports it (the stand-alone header rule on the numbers-as-names gave a false positive on k4 k25 and is skipped there)
    assert r.returncode == 1 and "after a last-use read dropped it" in r.stderr


def test_a_drop_followed_by_a_read_through_a_shared_register_is_rejected(agx3c_bin):
    """the drop dataflow is per physical register: v0 dropped in R3, then another value read from R3 without a write in between"""
    ls = ["op12715 R3, #0x0, #0x1",
          "op11079 R4, #0x0, #0x1, R3, #0x10",
          "op11079 R5, #0x0, #0x1, R3, #0x0",
          "op706 #0x0"]
    r = run_bin(agx3c_bin, "validate", write("drop_read.s", lines_of(*ls)))
    assert r.returncode == 1 and "after a last-use read dropped it" in r.stderr
    ls[2] = "op12715 R3, #0x0, #0x7\nop11079 R5, #0x0, #0x1, R3, #0x10"       # written in between: fine
    assert run_bin(agx3c_bin, "validate", write("drop_write.s", lines_of(*ls[:2], ls[2], "op706 #0x0"))).returncode == 0


def test_the_deliberate_misallocation_hook_is_caught_at_compile_time(agx3c_bin):
    r = run_bin(agx3c_bin, "compile", "k03", "--test-bad-ra")
    assert r.returncode == 1 and "two live values in one register" in r.stderr

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shape test (task S2.2): every control-flow construct the back end emits has a hardware-passed precedent.

The precedent table is rebuilt here, independently of the C code, from the decoded hardware-passed kernels (the kernel table entries
with a PASS verdict and the passed replays of Apple's kernels): for each construct (if scope / loop scope) its own shape (push id, the
flag-writing compare before it, the pop; operand-kind signatures and the nest number), every break (id, flag writer, nest), the back
edge, the nesting edge (parent construct -> child construct, nest numbers) and adjacent siblings. Run with -s to print the mapping
"our construct -> hardware kernels that show it". Anything without a precedent must be refused by default (see test_s2_refusals)."""
import pytest

from test_s2_common import (PROVEN_CF, HwTable, agx3c_bin, compile_extra, compile_k, constructs, precedent_of,  # noqa: F401
                            run_bin)
from tools.agx3c.interp import textasm

EXTRA_PROVEN = ["x06", "x07", "x08", "x09", "x10", "x11", "x12", "x13", "x14"]


@pytest.fixture(scope="module")
def hw():
    return HwTable()


def rows_of(text, hw):
    return precedent_of(hw, constructs(textasm.load(text)))


def show(name, rows):
    print("== %s" % name)
    for d, ks in rows:
        print("   %-62s -> %s" % (d, ", ".join(sorted(ks)[:4]) if ks else "NO HARDWARE PRECEDENT"))


@pytest.mark.parametrize("k", PROVEN_CF)
def test_kernel_constructs_have_hardware_precedents(agx3c_bin, hw, k):
    text, _d, _r = compile_k(agx3c_bin, k)
    rows = rows_of(text, hw)
    show(k, rows)
    assert rows
    assert [d for d, ks in rows if not ks] == []


@pytest.mark.parametrize("x", EXTRA_PROVEN)
def test_extra_kernel_constructs_have_hardware_precedents(agx3c_bin, hw, x):
    text, r = compile_extra(agx3c_bin, x)
    assert r.returncode == 0, r.stderr
    rows = rows_of(text, hw)
    show(x, rows)
    # x13 (if-conversion only) has no scope inside its loop: the loop is the only construct
    assert [d for d, ks in rows if not ks] == []


def test_the_table_has_the_expected_hardware_facts(hw):
    """pins the table to what the kernel table shows (so that a decoder or verdict change does not silently widen it)"""
    assert {("if", 1), ("if", 2), ("if", 3), ("loop", 1), ("loop", 2)} <= {(k[0], k[1]) for k in hw.own}
    assert ((("if", 1), ("if", 2)) in hw.edge) and ((("if", 2), ("if", 3)) in hw.edge) and ((("if", 1), ("loop", 2)) in hw.edge)
    assert (("loop", 1), ("if", 2)) not in hw.edge and (("loop", 1), ("loop", 2)) not in hw.edge          # no if or loop inside a loop
    assert (("loop", 2), ("loop", 3)) not in hw.edge and (("if", 2), ("loop", 3)) not in hw.edge
    assert not any(k[0] == "if" and k[1] > 3 for k in hw.own)
    assert (("if", 1), ("if", 1)) in hw.sib
    assert not any(k[0] == "if" and k[1] == 2 and k[2][0] == 603 for k in hw.own)    # op603 only at nest 1
    # op598 / op599 at the loop's own nest 1 and 2 only
    assert {k[0] for k in hw.brk} == {1, 2}


def test_unproven_k12_lists_exactly_the_shapes_without_precedent(agx3c_bin, hw):
    """k12 --unproven nests loops: the construct list must show NO precedent for exactly the nested-loop edges (that is why the default
    compile refuses it); everything else in it has one"""
    text, _d, r = compile_k(agx3c_bin, "k12", "--unproven")
    assert r.returncode == 0, r.stderr
    rows = rows_of(text, hw)
    show("k12 --unproven", rows)
    missing = [d for d, ks in rows if not ks]
    assert missing, "k12 is supposed to contain unproven shapes"
    assert all("loop" in d or "n=3" in d for d in missing), missing
    assert any("nesting loop3 inside loop2" in d for d in missing)


def test_instruction_level_signatures_of_the_flag_compare(agx3c_bin, hw):
    """the compare in front of every push / break is op11169 FLAG0, #w, #cc, R, #m, #imm (kind signature as in cf_if_st / cf_nest3 /
    cf_loop_brk3) and the push / break read FLAG0 only (FLAG1 is used by Apple for the inner break of nested loops: not emitted)"""
    for k in PROVEN_CF:
        text, _d, _r = compile_k(agx3c_bin, k)
        ins = textasm.load(text)
        for i, x in enumerate(ins):
            if x.op in (602, 603, 598, 599) and x.ops[1][0] != "FLAGTRUE":
                assert x.ops[1] == ("FLAG", 0)
                assert ins[i - 1].op == 11169 and ins[i - 1].ops[0] == ("FLAG", 0)

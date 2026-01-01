# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S1 unit tests of the back-end passes, driven through `agx3c passes|validate|ra` on hand-made listings
(register numbers are virtual registers): liveness / last use, the token (wait) pass, the validators, trivial RA.
The interpreter does not model load latency (docs/INTERP-GAPS.md), so the wait bits are tested here and by their
shape against the hardware-passed kernels (test_s1_shapes.py)."""
import random

import pytest

from test_s1_common import agx3c_bin, insns, passes, run_bin, write_listing  # noqa: F401
from tools.agx3c.interp import lastuse


def mods(lines):
    """-> per instruction {operand index: value} of the immediates"""
    return [{i: v for i, (k, v) in enumerate(ins.ops) if k == '#'} for ins in insns(lines)]


# ---------------------------------------------------------------- last use
def test_lastuse_basic(agx3c_bin):
    r, out = passes(agx3c_bin, [
        "op12715 R0, #0x0, #0x5",
        "op12715 R1, #0x0, #0x6",
        "op11082 R2, #0x0, R0, #0x0, R1, #0x0",
        "op11082 R3, #0x0, R2, #0x0, R0, #0x0",
        "op706 #0x0"], "--lastuse")
    assert r.returncode == 0, r.stderr
    assert out[2] == "op11082 R2, #0x0, R0, #0x20, R1, #0x10"      # R0 is read again soon: kept (#0x20); R1 ends
    assert out[3] == "op11082 R3, #0x0, R2, #0x10, R0, #0x10"      # last reads


def test_value_read_twice_by_one_instruction_gets_drop_on_both(agx3c_bin):
    r, out = passes(agx3c_bin, [
        "op12715 R0, #0x0, #0x5",
        "op12715 R1, #0x0, #0x6",
        "op10605 R2, #0x0, #0x7, R0, #0x0, R1, #0x0, R0, #0x0, R1, #0x0",
        "op706 #0x0"], "--lastuse")
    assert out[2] == "op10605 R2, #0x0, #0x7, R0, #0x10, R1, #0x10, R0, #0x10, R1, #0x10"


def test_near_hint_distance_three(agx3c_bin):
    """#0x20 when the next reader is within 3 instructions, #0x00 beyond"""
    def prog(fillers):
        return (["op12715 R0, #0x0, #0x5", "op12715 R1, #0x0, #0x1",
                 "op11082 R2, #0x0, R0, #0x0, R1, #0x0"] +
                ["op12715 R%d, #0x0, #0x1" % (3 + i) for i in range(fillers)] +
                ["op11082 R9, #0x0, R0, #0x0, R3, #0x0", "op706 #0x0"])
    r, out = passes(agx3c_bin, prog(2), "--lastuse")      # the second reader is the 3rd instruction after the first
    assert out[2] == "op11082 R2, #0x0, R0, #0x20, R1, #0x10"
    r, out = passes(agx3c_bin, prog(3), "--lastuse")      # the 4th
    assert out[2] == "op11082 R2, #0x0, R0, #0x0, R1, #0x10"


def test_memory_index_never_gets_the_near_hint(agx3c_bin):
    r, out = passes(agx3c_bin, [
        "op14980 R0, #0x0, SR_TP_IN_GRID_X, #0x0",
        "op13555 R1, #0x0, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4",
        "op13555 R2, #0x0, #0x20000812, U0/8, #0x0, R0, #0x0, #0x4, #0x4",
        "op11082 R3, #0x0, R1, #0x0, R2, #0x0",
        "op17333 R3, #0x0, #0x20000812, U2/8, #0x0, R0, #0x0, #0x0, #0x4",
        "op706 #0x0"], "--lastuse")
    assert r.returncode == 0, r.stderr
    assert ", R0, #0x0, #0x0, #0x4" in out[1] and ", R0, #0x0, #0x4, #0x4" in out[2]   # kept index reads: #0x00
    assert ", R0, #0x10, #0x0, #0x4" in out[4]                                         # the last index read drops
    assert out[4].startswith("op17333 R3, #0x10,")                                      # data last use: bit 4 of the flags word


def test_redefinition_by_the_reading_instruction_is_a_last_use(agx3c_bin):
    r, out = passes(agx3c_bin, [
        "op12715 R0, #0x0, #0x5",
        "op12715 R1, #0x0, #0x6",
        "op11082 R0, #0x0, R0, #0x0, R1, #0x0",     # rd = rd + x reads rd with #0x10 (ISA reference 2)
        "op11082 R2, #0x0, R0, #0x0, R0, #0x0",
        "op706 #0x0"], "--lastuse")
    assert out[2] == "op11082 R0, #0x0, R0, #0x10, R1, #0x10"
    assert out[3] == "op11082 R2, #0x0, R0, #0x10, R0, #0x10"


def _random_program(rng):
    """straight-line program: ldimm / iadd / and / xor / imul / fmul / ffma over earlier registers; returns the lines"""
    lines, n = [], 0
    for _ in range(rng.randint(3, 9)):
        lines.append("op12715 R%d, #0x0, #%#x" % (n, rng.randrange(1 << 32)))
        n += 1
    for _ in range(rng.randint(5, 25)):
        pick = lambda: "R%d" % rng.randrange(n)
        kind = rng.choice(["iadd", "and", "xor", "imul", "fma"])
        if kind == "fma":
            lines.append("op2212 R%d, #0x0, %s, #0x0, %s, #0x0, %s, #0x0" % (n, pick(), pick(), pick()))
        elif kind == "imul":
            lines.append("op11756 R%d, #0x0, %s, #0x0, %s, #0x0, #0x0" % (n, pick(), pick()))
        else:
            op = {"iadd": 11082, "and": 443, "xor": 17880}[kind]
            lines.append("op%d R%d, #0x0, %s, #0x0, %s, #0x0" % (op, n, pick(), pick()))
        n += 1
    lines.append("op706 #0x0")
    return lines


@pytest.mark.parametrize("seed", range(40))
def test_lastuse_random_programs_against_an_independent_model(agx3c_bin, seed):
    """the pass against a straightforward Python model (last reader per register, distance rule) and against
    interp/lastuse.py (lint finds no read after a drop; no #0x10 on a value that is read again)"""
    rng = random.Random(seed)
    lines = _random_program(rng)
    r, out = passes(agx3c_bin, lines, "--lastuse", name="rand%d.s" % seed)
    assert r.returncode == 0, r.stderr
    prog = insns(out)
    assert lastuse.lint(prog) == []
    assert lastuse.renormalise(prog, lastuse.jump_target_by_offset(prog)) == []
    rw = [lastuse.reads_writes(i) for i in prog]
    for i, ins in enumerate(prog):
        for _oi, hs, mi in rw[i][0]:
            later = [j for j in range(i + 1, len(prog)) if any(h in hs2 for _o, hs2, _m in rw[j][0] for h in hs)]
            m = lastuse.mod_of(ins, mi)
            if not later:
                assert m & 0x30 == 0x10, (i, ins.text())
            elif later[0] - i <= 3:
                assert m & 0x30 == 0x20, (i, ins.text())
            else:
                assert m & 0x30 == 0x00, (i, ins.text())


# ---------------------------------------------------------------- validator
def test_validator_rejects_a_read_after_a_drop(agx3c_bin):
    p = write_listing("rad.s", "\n".join([
        "op12715 R0, #0x0, #0x5",
        "op12715 R1, #0x0, #0x6",
        "op11082 R2, #0x0, R0, #0x10, R1, #0x10",
        "op11082 R3, #0x0, R0, #0x10, R2, #0x10",     # R0 was dropped above
        "op706 #0x0"]) + "\n")
    r = run_bin(agx3c_bin, "validate", p)
    assert r.returncode == 1
    assert "read of R0 after a last-use read dropped it" in r.stderr


def test_validator_accepts_a_redefinition_between(agx3c_bin):
    p = write_listing("redef.s", "\n".join([
        "op12715 R0, #0x0, #0x5",
        "op11082 R2, #0x0, R0, #0x10, R0, #0x10",
        "op12715 R0, #0x0, #0x7",                      # written again: readable again
        "op11082 R3, #0x0, R0, #0x10, R2, #0x10",
        "op706 #0x0"]) + "\n")
    r = run_bin(agx3c_bin, "validate", p)
    assert r.returncode == 0, r.stderr


def test_validator_rejects_a_value_read_twice_with_one_drop(agx3c_bin):
    p = write_listing("twice.s", "\n".join([
        "op12715 R0, #0x0, #0x5",
        "op11082 R2, #0x0, R0, #0x10, R0, #0x20",
        "op706 #0x0"]) + "\n")
    r = run_bin(agx3c_bin, "validate", p)
    assert r.returncode == 1 and "read twice" in r.stderr


def test_validator_rejects_unusable_registers(agx3c_bin):
    p = write_listing("r126.s", "op12715 R126, #0x0, #0x5\nop706 #0x0\n")
    r = run_bin(agx3c_bin, "validate", p)
    assert r.returncode == 1 and "R126" in r.stderr


LOOP = ["op12715 R0, #0x0, #0x5", "block", "%s", "succ 1", "succ 2", "block", "op706 #0x0"]


def test_validator_loop_rule_drop_of_a_loop_carried_value(agx3c_bin):
    """design 6.2: a value that is live around the back edge must not be dropped inside the loop by an
    instruction that does not redefine it (the same dataflow with a back edge: block 1 is its own successor)"""
    bad = [l if l != "%s" else "op11082 R1, #0x0, R0, #0x10, R0, #0x10" for l in LOOP]
    r = run_bin(agx3c_bin, "validate", write_listing("loop_bad.s", "\n".join(bad) + "\n"))
    assert r.returncode == 1 and "after a last-use read" in r.stderr
    ok = [l if l != "%s" else "op11082 R0, #0x0, R0, #0x10, R0, #0x10" for l in LOOP]    # the accumulator: redefined by the reader
    r = run_bin(agx3c_bin, "validate", write_listing("loop_ok.s", "\n".join(ok) + "\n"))
    assert r.returncode == 0, r.stderr


def test_lastuse_pass_keeps_loop_invariants_alive(agx3c_bin):
    """the pass never puts #0x10 on the read of a loop-invariant value inside the loop"""
    body = [l if l != "%s" else "op11082 R1, #0x0, R0, #0x0, R0, #0x0" for l in LOOP]
    r, out = passes(agx3c_bin, body, "--lastuse")
    assert r.returncode == 0, r.stderr
    assert "op11082 R1, #0x0, R0, #0x0, R0, #0x0" in out          # R0 keeps #0x00 inside the loop (live around the back edge)


# ---------------------------------------------------------------- tokens and waits
LD = "op13555 R%d, #0x800000, #0x20000812, U%d/8, #0x0, R0, #0x0, #0x%x, #0x4"
RLD = "op14980 R%d, #0x0, SR_TP_IN_GRID_X, #0x0"


def test_wait_bits_single_load(agx3c_bin):
    r, out = passes(agx3c_bin, [
        RLD % 0, LD % (1, 0, 0), "op12715 R2, #0x0, #0x5",
        "op11082 R3, #0x0, R1, #0x0, R2, #0x0",
        "op17333 R3, #0x0, #0x20000812, U2/8, #0x0, R0, #0x0, #0x0, #0x4",
        "op706 #0x0"], "--waits")
    assert r.returncode == 0, r.stderr
    assert out[0] == "op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0"                               # token 1
    assert out[1] == "op13555 R1, #0x2001800000, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4"  # kernel `copy`
    assert out[3] == "op11082 R3, #0x80000000, R1, #0x0, R2, #0x0"                                # first consumer waits on bit 31
    assert out[4].startswith("op17333 R3, #0x0,")                                                 # nothing pending any more
    assert out[5] == "op706 #0x0"


def test_wait_bits_batch_of_loads(agx3c_bin):
    """one wait covers the whole batch; first / middle / last load flags as in kernels g3_ld_imm and g3_buf8"""
    r, out = passes(agx3c_bin, [
        RLD % 0, LD % (1, 0, 0), LD % (2, 2, 0), LD % (3, 4, 0),
        "op11082 R4, #0x0, R1, #0x0, R2, #0x0",
        "op11082 R5, #0x0, R4, #0x0, R3, #0x0",
        "op706 #0x0"], "--waits")
    assert [l.split(",")[1].strip() for l in out[1:4]] == ["#0x1800000", "#0x800000", "#0x2000800000"]
    assert out[4].split(",")[1].strip() == "#0x80000000"
    assert out[5].split(",")[1].strip() == "#0x0"           # R3 (last load) needs nothing more: same token


def test_wait_bits_rld_consumed_by_alu_uses_its_own_token(agx3c_bin):
    """kernel g5_sr_tid_x: second rld with token 2, its consumer waits with bit 25"""
    r, out = passes(agx3c_bin, [
        RLD % 0, LD % (1, 0, 0), RLD % 2,
        "op11082 R3, #0x0, R1, #0x0, R2, #0x0",
        "op706 #0x0"], "--waits")
    assert out[2] == "op14980 R2, #0x200000, SR_TP_IN_GRID_X, #0x0"
    assert out[3].split(",")[1].strip() == "#0x82000000"


def test_end_waits_for_everything_pending(agx3c_bin):
    r, out = passes(agx3c_bin, [RLD % 0, LD % (1, 0, 0), "op706 #0x0"], "--waits")
    assert out[1].split(",")[1].strip() == "#0x2001800000"        # last load of the batch marked
    assert out[2] == "op706 #0x80000000"


def test_rld_tokens_rotate_and_exhaust(agx3c_bin):
    lines = [RLD % i for i in range(7)]
    lines += ["op11082 R%d, #0x0, R%d, #0x0, R%d, #0x0" % (10 + i, i, i + 1) for i in range(0, 6)]
    r, out = passes(agx3c_bin, lines + ["op706 #0x0"], "--waits")
    assert r.returncode == 0, r.stderr
    assert [l.split(",")[1].strip() for l in out[:7]] == ["#0x%x00000" % t for t in range(1, 8)]
    r, out = passes(agx3c_bin, [RLD % i for i in range(8)] + ["op706 #0x0"], "--waits")
    assert r.returncode == 1 and "token exhaustion" in r.stderr


def test_wait_validator_rejects_a_missing_wait(agx3c_bin):
    p = write_listing("nowait.s", "\n".join([
        "op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0",
        "op13555 R1, #0x2001800000, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4",
        "op11082 R2, #0x0, R1, #0x0, R1, #0x0",          # reads the load result without bit 31
        "op706 #0x0"]) + "\n")
    r = run_bin(agx3c_bin, "validate", p, "--waits")
    assert r.returncode == 1 and "without its wait bit" in r.stderr
    p = write_listing("nolast.s", "\n".join([
        "op14980 R0, #0x100000, SR_TP_IN_GRID_X, #0x0",
        "op13555 R1, #0x1800000, #0x20000812, U0/8, #0x0, R0, #0x0, #0x0, #0x4",   # no bit 37
        "op11082 R2, #0x80000000, R1, #0x0, R1, #0x0",
        "op706 #0x0"]) + "\n")
    r = run_bin(agx3c_bin, "validate", p, "--waits")
    assert r.returncode == 1 and "bit 37" in r.stderr


# ---------------------------------------------------------------- register allocation
def test_trivial_ra_one_register_per_value_and_clean_failure(agx3c_bin):
    ok = ["op12715 R%d, #0x0, #0x1" % (200 + i) for i in range(126)] + ["op706 #0x0"]
    p = write_listing("ra_ok.s", "\n".join(ok) + "\n")
    r = run_bin(agx3c_bin, "ra", p, "--ra-policy=trivial")          # S4: the S1 allocation is kept as --ra-policy=trivial
    assert r.returncode == 0, r.stderr
    assert r.stdout.splitlines()[-2] == "op12715 R125, #0x0, #0x1"       # R0..R125 are all usable
    over = ["op12715 R%d, #0x0, #0x1" % (200 + i) for i in range(127)] + ["op706 #0x0"]
    p = write_listing("ra_over.s", "\n".join(over) + "\n")
    r = run_bin(agx3c_bin, "ra", p, "--ra-policy=trivial")
    assert r.returncode == 1 and "register pressure" in r.stderr and "126" in r.stderr


def test_parse_errors_are_reported_not_crashes(agx3c_bin):
    for text in ["op99999 R0, #0x0\n", "op12715 R0, #0x0\n", "garbage\n", "op12715 R0, #0x0, #zz\n"]:
        p = write_listing("bad.s", text)
        r = run_bin(agx3c_bin, "validate", p)
        assert r.returncode == 2 and "parse error" in r.stderr, text

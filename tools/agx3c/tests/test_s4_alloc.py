# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S4: the register allocator (be/agx3_ra.c) on the real kernels.

k01..k11 compile with the new allocator under both policies and match the C references in the interpreter (200 seeds x 64 lanes, strict last use);
the extra kernels x01..x14 match their Python references; lint, `validate --waits` and the allocation validator accept; the register count never
exceeds the trivial allocation (one register per value, the S1/S2 baseline: `--ra-policy=trivial`) and the table before / after is printed (-s) and
written to $AGX3C_S4_SCRATCH/pytest/ra-table.txt; phi copies disappear; the conventions taken from the hardware-passed kernels hold in the output.
"""
import json
import random
import re

import pytest

from test_s1_extra import EXTRAS as X1, word as xword
from test_s2_common import M, SENT, run_words
from test_s2_extra import EXTRAS as X2, crafted
from test_s4_common import (K_ALL, K_CF, NSEEDS, POLICIES, SCRATCH, X_CF, X_S1, agx3c_bin, compile_any, listing_path,  # noqa: F401
                            mismatch, policy_flags, run_bin, s0dump, stats)
from tools.agx3c.interp import ktab, lastuse, runner, textasm

XREF = dict(X1)
XREF.update(X2)
ALLK = [("compile", k) for k in K_ALL] + [("extra", x) for x in X_S1] + [("extra-cf", x) for x in X_CF]


def test_register_and_instruction_table_before_after(agx3c_bin):
    """trivial (S1/S2) vs compact vs corpus: registers and instructions per kernel. compact never needs more than trivial; the loops lose their phi copies."""
    rows, lines = [], []
    hdr = "%-5s | %12s | %12s | %12s | %s" % ("kernel", "trivial i/r", "compact i/r", "corpus i/r", "phi copies removed (compact)")
    lines.append(hdr)
    tot = [0, 0]
    for cmd, k in ALLK:
        t = stats(agx3c_bin, cmd, k, "--ra-policy=trivial")
        c = stats(agx3c_bin, cmd, k)
        p = stats(agx3c_bin, cmd, k, "--ra-policy=corpus")
        assert c[1] <= t[1], "%s: compact needs %d registers, trivial %d" % (k, c[1], t[1])
        assert c[0] <= t[0], "%s: more instructions than trivial" % k
        assert p[1] <= 126
        tot[0] += t[1]
        tot[1] += c[1]
        rows.append((k, t, c, p))
        lines.append("%-5s | %6d/%-5d | %6d/%-5d | %6d/%-5d | %d" % (k, t[0], t[1], c[0], c[1], p[0], p[1], t[0] - c[0]))
    lines.append("sum of registers: trivial %d, compact %d" % tuple(tot))
    SCRATCH.mkdir(parents=True, exist_ok=True)
    (SCRATCH / "ra-table.txt").write_text("\n".join(lines) + "\n")
    print("\n" + "\n".join(lines))
    assert tot[1] * 2 < tot[0]                        # reuse is real: less than half of the registers over the whole set
    by = {k: (t, c) for k, t, c, _p in rows}
    for k in ("k09", "k10", "k11", "x06", "x09", "x11", "x12", "x13", "x14"):      # kernels with phis: copies coalesced away
        t, c = by[k]
        assert c[0] < t[0], "%s: no phi copy was removed" % k
    for k in ("k03", "k04", "k05", "k06", "k07", "x01", "x02", "x03", "x04", "x05"):
        t, c = by[k]
        assert c[1] * 3 <= t[1] * 2, "%s: expected at most two thirds of the trivial registers (%d -> %d)" % (k, t[1], c[1])


@pytest.mark.parametrize("policy", POLICIES)
@pytest.mark.parametrize("k", K_ALL)
def test_k_kernels_match_reference_strict(agx3c_bin, s0dump, k, policy):
    """200 seeds x 64 lanes, bit-exact, no stray write, no read after a last-use read (strict interpreter)"""
    text, _d, r = compile_any(agx3c_bin, "compile", k, *policy_flags(policy))
    assert r.returncode == 0, r.stderr
    prog = textasm.load(text)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    assert len(s0["seeds"]) >= NSEEDS
    from test_s1_common import run_seed
    for sd in s0["seeds"][:NSEEDS]:
        m, out = run_seed(prog, s0, sd, strict=True)
        exp = sd["expw"]
        assert out[:len(exp)] == exp, "%s/%s seed %d: %s" % (k, policy, sd["seed"], [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]][:4])
        assert all(w == ktab.SENTINEL for w in out[len(exp):])
        assert not m.violations, m.violations[:2]


@pytest.mark.parametrize("policy", POLICIES)
@pytest.mark.parametrize("name", sorted(XREF))
def test_extra_kernels_match_python_reference_strict(agx3c_bin, name, policy):
    ref, nbuf = XREF[name]
    cmd = "extra" if name in X_S1 else "extra-cf"
    text, _d, r = compile_any(agx3c_bin, cmd, name, *policy_flags(policy))
    assert r.returncode == 0, r.stdout + r.stderr
    prog = textasm.load(text)
    cases = [(n, a, c) for n, a, c in crafted(name)] if name in X2 else []
    for seed in range(200 - len(cases)):
        rng = random.Random(40000 + 1000 * int(name[1:]) + seed)
        cases.append(("seed %d" % seed, [xword(rng) for _ in range(72)], [xword(rng) for _ in range(64)]))
    for label, a, c in cases:
        exp = ref(a, c)
        m, out = run_words(prog, a, c if nbuf > 2 else None, nout=len(exp), nbuf=nbuf, strict=True)
        bad = [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]]
        assert not bad, "%s/%s %s: %s" % (name, policy, label, bad[:4])
        assert not m.violations, (name, label, m.violations[:2])
        assert all(w == SENT for w in out[len(exp):])


@pytest.mark.parametrize("policy", POLICIES)
@pytest.mark.parametrize("cmd,k", ALLK)
def test_lint_and_validators_accept(agx3c_bin, cmd, k, policy):
    text, _d, r = compile_any(agx3c_bin, cmd, k, *policy_flags(policy))
    assert r.returncode == 0
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    assert lastuse.renormalise(prog, lastuse.jump_target_by_offset(prog)) == []
    p = listing_path(cmd, k, *policy_flags(policy))
    rv = run_bin(agx3c_bin, "validate", p, "--waits")
    assert rv.returncode == 0, rv.stderr
    assert "R126" not in text and "R127" not in text
    # the back end also validated the allocation (values, not registers) while compiling: a rejected one would have failed the compile


def _decode(text):
    return textasm.load(text)


def _redefining_reads(prog):
    """[(index, op, modifier)] of every source register read by an instruction that also writes it (`rd = rd + x`)"""
    out = []
    for i, ins in enumerate(prog):
        try:
            rd, wr = lastuse.reads_writes(ins)
        except KeyError:
            continue
        for _oi, hs, mi in rd:
            if hs and hs <= wr:
                out.append((i, ins.op, lastuse.mod_of(ins, mi), ins))
    return out


@pytest.mark.parametrize("cmd,k", ALLK)
def test_convention_drop_on_redefining_read(agx3c_bin, cmd, k):
    """Hardware-passed kernels (surveyed over the 236 decoded kernels: 1020 fadd, 2212 fma, 11082 iadd, 11079, 17880 xor, ... 1100+ instructions with dst == a source)
    put #0x10 on a read of the register the same instruction rewrites (`R4 = R4 + x`); the only exceptions in that survey are two ids that carry #0x20 (12104, 10225 in
    the i2f / f2i kernels, which the S1 table copies as they are) and device loads (#0x00, the allocator keeps a load's destination away from its sources).
    The allocator creates such instructions all the time now (reuse): they must follow the convention."""
    text, _d, _r = compile_any(agx3c_bin, cmd, k)
    prog = _decode(text)
    n = 0
    for i, op, m, ins in _redefining_reads(prog):
        n += 1
        if op in (12104, 10225):
            assert m & 0x30 in (0x10, 0x20), (k, i, ins.text())
        else:
            assert m & 0x10, "%s instruction %d (%s): a read of the register the instruction rewrites without #0x10" % (k, i, ins.text())
        assert op != 13555, "%s: a load overwrites its own index register" % k
    if k in ("k03", "k04"):
        assert n >= 3                                   # reuse really produces them


def test_loop_carried_values_keep_one_register_across_the_back_edge(agx3c_bin):
    """k10: s and j each live in ONE register for the whole loop (no copy at the latch: `R = R + x` with #0x10 on the redefining read),
    and the loop-live registers are never dropped elsewhere inside the loop"""
    text, _d, _r = compile_any(agx3c_bin, "compile", "k10")
    lines = [ln for ln in text.splitlines() if ln.startswith("op") or ln.startswith("L")]
    top = lines.index("L0:")
    back = next(i for i, ln in enumerate(lines) if ln.startswith("op478"))
    body = lines[top + 1:back]
    assert not any(ln.startswith("op11079") and re.match(r"op11079 (R\d+), #0x0, #0x0, \1\b", ln) for ln in body)      # no self copy
    # s += a >> j : the accumulate is `op11082 Rs, #0x0, Rs, #0x10, Rt, #0x10`; j += 1 is `op11079 Rj, #0x0, #0x1, Rj, #0x10`
    acc = [ln for ln in body if ln.startswith("op11082")]
    inc = [ln for ln in body if ln.startswith("op11079")]
    assert len(acc) == 1 and len(inc) == 1
    ra, rs = re.match(r"op11082 (R\d+), #0x0, (R\d+), #0x10", acc[0]).groups()
    assert ra == rs
    rj1, rj2 = re.match(r"op11079 (R\d+), #0x0, #0x1, (R\d+), #0x10", inc[0]).groups()
    assert rj1 == rj2
    # the only #0x10 reads inside the loop are reads by instructions that rewrite the register, or loop-local temporaries
    # (the interpreter's strict mode and the lint in test_lint_and_validators_accept check the rest)


def test_phi_copies_that_remain_need_a_cycle_or_a_producer(agx3c_bin):
    """x06 (a swap pair in the loop): the cycle still needs a scratch register (3 moves); the other phi copies coalesce. Copies of a value that a
    device load / rld defines are kept (the wait of the token stays at the copy), but then the register is the same (`R2 = R2`, the wait carrier)"""
    t, _d, _r = compile_any(agx3c_bin, "extra-cf", "x06")
    copies = [re.match(r"op11079 (R\d+), #0x0, #0x0, (R\d+)", ln).groups() for ln in t.splitlines() if re.match(r"op11079 R\d+, #0x0, #0x0, R\d+", ln)]
    real = [c for c in copies if c[0] != c[1]]
    assert len(real) == 3, copies
    assert len({c[0] for c in real} | {c[1] for c in real}) == 3            # swap through one scratch register: three distinct registers
    t0, _d, _r = compile_any(agx3c_bin, "extra-cf", "x06", "--ra-policy=trivial")
    assert len([ln for ln in t0.splitlines() if re.match(r"op11079 R\d+, #0x0, #0x0, R\d+", ln)]) > len(copies) - 1


def test_no_coalesce_switch_keeps_the_copies(agx3c_bin):
    a = stats(agx3c_bin, "compile", "k10")
    b = stats(agx3c_bin, "compile", "k10", "--ra-no-coalesce")
    assert b[0] > a[0] and b[1] >= a[1]


def test_policies_differ_and_are_deterministic(agx3c_bin):
    a, _d, _r = compile_any(agx3c_bin, "compile", "k04")
    b, _d, _r = compile_any(agx3c_bin, "compile", "k04", "--ra-policy=corpus")
    assert a != b
    r = run_bin(agx3c_bin, "compile", "k04", "--ra-policy=corpus", "--print")
    assert "R" in r.stdout and r.returncode == 0
    r1 = run_bin(agx3c_bin, "compile", "k11", "--print")
    r2 = run_bin(agx3c_bin, "compile", "k11", "--print")
    assert r1.stdout == r2.stdout
    assert run_bin(agx3c_bin, "compile", "k04", "--ra-policy=nope").returncode == 2


def test_register_one_hundred_twenty_six_never_appears_and_the_limit_is_exact(agx3c_bin):
    """s07 needs exactly R0..R125; s08 is one value more: clean error. The hook --ra-limit=N makes the same failure cheap on small kernels"""
    t, _d, r = compile_any(agx3c_bin, "s4", "s07")
    assert r.returncode == 0, r.stdout
    assert "R125" in t and "R126" not in t and "R127" not in t
    r = run_bin(agx3c_bin, "compile", "k04", "--ra-limit=3", "--no-spill")        # S6: spilling is on by default; --no-spill is the S4 behaviour
    assert r.returncode == 1 and "out of registers (spilling is stage S6)" in r.stderr
    r = run_bin(agx3c_bin, "compile", "k04", "--ra-limit=3")
    assert r.returncode == 0 and "frame_words=" in r.stdout, r.stderr + r.stdout
    r = run_bin(agx3c_bin, "compile", "k04", "--ra-limit=4")
    assert r.returncode == 0, r.stderr

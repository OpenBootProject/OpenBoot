# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The extra control-flow kernels x06..x14 (be/agx3c_extra_cf.c): paths that k08..k12 do not reach (swap cycle in the parallel copy,
stores in both arms, early returns, a loop bound read from a buffer with a load and the thread id inside the loop, three nested ifs,
a loop inside an if, two breaks, if-conversion inside a loop, a value defined in a break arm). Not hardware kernels; interpreter only.
References are Python. Inputs: random words, plus crafted sets that force loops with 0, 1 and many trips in the same simdgroup and
ifs taken by every lane, by none and by some. Lane divergence is measured on the interpreter's mask trace."""
import random

import pytest

from test_s2_common import M, SENT, Div, agx3c_bin, compile_extra, run_bin, run_words, write, SCRATCH  # noqa: F401
from tools.agx3c.interp import lastuse, textasm


def u(x):
    return x & M


def x06(a, c):
    out = [SENT] * 192
    for i in range(64):
        n = (a[i] >> 28) & 7
        va, vb, vc = a[i], a[i + 1], 0
        for _ in range(n):
            va, vb, vc = vb, va, u(vc + va * 3)
        out[i], out[64 + i], out[128 + i] = va, vb, vc
    return out


def x07(a, c):
    out = [SENT] * 128
    for i in range(64):
        if a[i] & 1:
            out[i] = a[i] ^ 0x55
        else:
            out[64 + i] = u(a[i] * 3)
    return out


def x08(a, c):
    out = [SENT] * 128
    for i in range(64):
        if (a[i] & 3) == 3:
            continue
        out[i] = u(a[i] + 1)
        if a[i] & 8:
            continue
        out[64 + i] = u(a[i] + 2)
    return out


def x09(a, c):
    out = [SENT] * 64
    for i in range(64):
        s = 0
        for j in range(c[i] & 15):
            s = u(s + (a[(j + i) & 63] ^ j))
        out[i] = s
    return out


def x10(a, c):
    out = [SENT] * 192
    for i in range(64):
        if a[i] & 1:
            out[i] = u(a[i] + 11)
            if a[i] & 2:
                out[64 + i] = u(a[i] + 22)
                if a[i] & 4:
                    out[128 + i] = u(a[i] + 33)
    return out


def x11(a, c):
    out = [SENT] * 128
    for i in range(64):
        if a[i] & 1:
            s = 0
            for j in range((a[i] >> 1) & 7):
                s = u(s + j * a[i])
            out[i] = s
        else:
            out[64 + i] = u(a[i] + 7)
    return out


def x12(a, c):
    out = [SENT] * 128
    for i in range(64):
        n, s, j = c[i] & 7, a[i], 0
        while True:
            if j >= n:
                break
            if ((s ^ j) & 0x30) == 0x30:
                break
            s = u(s * 5 + j)
            j += 1
        out[i], out[64 + i] = s, j
    return out


def x13(a, c):
    out = [SENT] * 64
    for i in range(64):
        s = 0
        for j in range(8):
            if (a[i] >> j) & 1:
                s = u(s + j * 3) if j & 1 else s ^ (j + 1)
            else:
                s = u(s + 1)
        out[i] = s
    return out


def x14(a, c):
    out = [SENT] * 64
    for i in range(64):
        n = a[i] & 7
        out[i] = u(n * 3 + a[i])
    return out


EXTRAS = {"x06": (x06, 2), "x07": (x07, 2), "x08": (x08, 2), "x09": (x09, 3), "x10": (x10, 2), "x11": (x11, 2), "x12": (x12, 3),
          "x13": (x13, 2), "x14": (x14, 2)}
# kernels in which lanes of a simdgroup take different paths on random inputs, and the op the split shows up at
DIVERGENT = {"x06": "op599", "x07": "op602", "x08": "op602", "x09": "op599", "x10": "op602", "x11": "op602", "x12": "op599"}


def word(rng):
    r = rng.random()
    if r < 0.5:
        return rng.getrandbits(32)
    if r < 0.8:
        return rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 15, 16, 0xffffffff, 0x80000000, 0x10000000, 0x70000000])
    return (1 << rng.randrange(32)) + rng.choice([-1, 0, 1]) & M


def crafted(name):
    """named input sets: trips 0 / 1 / many in one simdgroup, all lanes / no lane / some lanes taking an if"""
    sets = []
    lo = [0] * 72
    sets.append(("all zero", lo[:], [0] * 64))
    sets.append(("all ones", [M] * 72, [M] * 64))
    mix = [(i % 8) | (((i * 5) % 8) << 28) for i in range(72)]          # low 3 bits and bits 28..30 vary lane by lane: trips 0..7
    sets.append(("trips 0..7 by lane", mix, [(i % 16) for i in range(64)]))
    sets.append(("first simdgroup 0 trips, second many", [0] * 36 + [0x7000000f] * 36, [0] * 32 + [15] * 32))
    sets.append(("every lane odd, bits set", [0x0f] * 72, [7] * 64))
    sets.append(("every lane even, bits clear", [0x10] * 72, [0] * 64))
    sets.append(("lane 31 and 63 alone", [0 if i % 32 else 0xfffffffb for i in range(72)], [0 if i % 32 else 5 for i in range(64)]))
    return sets


def run_case(prog, ref, nbuf, a, c, strict=True, trace=None):
    exp = ref(a, c)
    m, out = run_words(prog, a, c if nbuf > 2 else None, nout=len(exp), nbuf=nbuf, strict=strict, trace=trace)
    return m, out, exp


@pytest.mark.parametrize("name", sorted(EXTRAS))
def test_extra_matches_python_reference(agx3c_bin, name):
    ref, nbuf = EXTRAS[name]
    text, r = compile_extra(agx3c_bin, name)
    assert r.returncode == 0, r.stderr
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    assert lastuse.renormalise(prog, lastuse.jump_target_by_offset(prog)) == []
    p = write(name + ".agx3s", text)
    rv = run_bin(agx3c_bin, "validate", p, "--waits")
    assert rv.returncode == 0, rv.stderr
    cases = [(n, a, c) for n, a, c in crafted(name)]
    for seed in range(60):
        rng = random.Random(7000 + 100 * int(name[1:]) + seed)
        cases.append(("seed %d" % seed, [word(rng) for _ in range(72)], [word(rng) for _ in range(64)]))
    for label, a, c in cases:
        m, out, exp = run_case(prog, ref, nbuf, a, c)
        bad = [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]]
        assert not bad, "%s %s: %s" % (name, label, bad[:4])
        assert not m.violations, (name, label, m.violations[:2])
        assert all(w == SENT for w in out[len(exp):])


@pytest.mark.parametrize("name", sorted(DIVERGENT))
def test_extra_lanes_diverge_on_random_inputs(agx3c_bin, name):
    ref, nbuf = EXTRAS[name]
    text, _r = compile_extra(agx3c_bin, name)
    prog = textasm.load(text)
    seeds_div = 0
    for seed in range(20):
        rng = random.Random(9100 + seed)
        a, c = [word(rng) for _ in range(72)], [word(rng) for _ in range(64)]
        d = Div()
        run_case(prog, ref, nbuf, a, c, strict=False, trace=d)
        if d.partial.get(DIVERGENT[name]):
            seeds_div += 1
    assert seeds_div >= 15, (name, seeds_div)


def trips(prog, ref, nbuf, a, c):
    """number of op478 executions with a non-empty mask per simdgroup: the trip count of the loop of that simdgroup"""
    counts = {}

    def tr(d):
        if d["insn"].startswith("op478") and d["mask"]:
            counts[d["simd"]] = counts.get(d["simd"], 0) + 1
    run_case(prog, ref, nbuf, a, c, strict=False, trace=tr)
    return counts


def test_x06_per_lane_trips_zero_one_many_in_one_simdgroup(agx3c_bin):
    ref, nbuf = EXTRAS["x06"]
    text, _r = compile_extra(agx3c_bin, "x06")
    prog = textasm.load(text)
    a = [(i % 8) << 28 | i for i in range(72)]          # lane i runs i % 8 trips: 0, 1, ..., 7
    seen = {}

    def tr(d):
        if d["insn"].startswith("op599") and d["simd"] == 0:
            seen.setdefault(d["mask"], d["mask_before"])
    m, out, exp = run_case(prog, ref, nbuf, a, [0] * 64, trace=tr)
    assert out[:len(exp)] == exp
    # the active mask of simdgroup 0 shrinks step by step as the lanes with fewer trips leave: 8 distinct non-empty masks
    assert len({k for k in seen if k}) >= 7 and 0 in seen


def test_x12_all_lanes_break_in_the_first_iteration_and_none_does(agx3c_bin):
    ref, nbuf = EXTRAS["x12"]
    text, _r = compile_extra(agx3c_bin, "x12")
    prog = textasm.load(text)
    for a, c in (([5] * 72, [0] * 64), ([0] * 72, [7] * 64)):      # n = 0: every lane breaks at once; s = 0, n = 7: the second break never fires early
        m, out, exp = run_case(prog, ref, nbuf, a, c)
        assert out[:len(exp)] == exp and not m.violations


def test_x11_loop_in_if_with_else_sibling_masks(agx3c_bin):
    """the then arm (a loop at nest 2) runs for the odd lanes only; the even lanes must neither write out[i] nor take part in the loop"""
    ref, nbuf = EXTRAS["x11"]
    text, _r = compile_extra(agx3c_bin, "x11")
    prog = textasm.load(text)
    a = [(i * 2 + 1) | (7 << 1) if i & 1 else i * 2 for i in range(72)]
    m, out, exp = run_case(prog, ref, nbuf, a, [0] * 64)
    assert out[:len(exp)] == exp
    assert all(out[i] == SENT for i in range(0, 64, 2)) and all(out[64 + i] == SENT for i in range(1, 64, 2))

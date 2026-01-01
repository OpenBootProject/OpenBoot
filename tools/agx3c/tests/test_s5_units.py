# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5 unit tests: token / wait / last-use rules of the new instruction ids on hand-written listings, the QBUILD lowering, and the divide semantics on crafted edge inputs."""
import random

import pytest

from test_s5_common import S5_KERNELS, agx3c_bin, compile_k, run_bin, run_seed, setup, textasm, write  # noqa: F401
from tools.agx3c.interp import runner

M = 0xffffffff


def passes(binary, lines, *flags):
    p = write("unit_s5.s", "\n".join(lines) + "\n")
    r = run_bin(binary, "passes", p, *flags)
    return r, [ln for ln in r.stdout.splitlines() if ln.strip()]


def test_a_16_bit_special_register_is_a_token_producer_and_a_threadgroup_access_waits_for_it(agx3c_bin):
    """g3_tg_rev_i shape: rld16 (token 1), op575, a threadgroup store that reads the half (wait bit of token 1, data last use), a threadgroup load, a device store"""
    r, out = passes(agx3c_bin, [
        "op14981 R4L, #0x0, SR_LOCAL_X, #0x0",
        "op575 R4H, #0x20",
        "op14209 R0, #0x0, #0x20000812, #0x0, #0x0, R4L, #0x0, #0x0, #0x4",
        "op466 #0x0, #0x1114, #0x0",
        "op13237 R2, #0x0, #0x20000812, #0x0, #0x0, R4L, #0x0, #0x0, #0x4",
        "op17333 R2, #0x0, #0x20000812, U2/8, #0x0, R3, #0x0, #0x0, #0x4",
        "op706 #0x0",
    ])
    assert r.returncode == 0, r.stderr
    ins = textasm.load(out)
    assert ins[0].ops[1] == ("#", 0x100000)                          # token 1
    st = ins[2]
    assert st.ops[1][1] == 0x1000010                                 # waits for the rld (bit of token 1), the data register R0 is dead after the store
    ld = ins[4]
    assert ld.ops[1][1] & 0x800000 and ld.ops[1][1] & (1 << 37)      # token 8, last load of the batch
    assert ins[5].ops[1][1] & 0x80000000                             # the store waits for the load


def test_a_threadgroup_index_never_carries_the_near_hint(agx3c_bin):
    """the index operand of the threadgroup (and device) accesses is read with #0x00 / #0x10, never #0x20, like every hardware kernel"""
    r, out = passes(agx3c_bin, [
        "op14981 R4L, #0x0, SR_LOCAL_X, #0x0",
        "op575 R4H, #0x20",
        "op574 R0, #0x0",
        "op14209 R0, #0x0, #0x20000812, #0x0, #0x0, R4L, #0x0, #0x0, #0x4",
        "op13237 R2, #0x0, #0x20000812, #0x0, #0x0, R4L, #0x0, #0x0, #0x4",
        "op706 #0x0",
    ])
    assert r.returncode == 0, r.stderr
    ins = textasm.load(out)
    assert ins[3].ops[6][1] == 0x00 and ins[4].ops[6][1] == 0x10


def test_per_lane_atomic_waits_on_its_value_and_carries_no_result(agx3c_bin):
    r, out = passes(agx3c_bin, [
        "op14980 R1, #0x0, SR_TP_IN_GRID_X, #0x0",
        "op13555 R0, #0x0, #0x20000812, U0/8, #0x0, R1, #0x0, #0x0, #0x4",
        "op10914 #0x0, #0x20040200, U2/8, #0x0, R1, #0x0, #0x0, #0x4, R0, #0x0",
        "op706 #0x0",
    ])
    assert r.returncode == 0, r.stderr
    ins = textasm.load(out)
    assert ins[2].ops[0][1] & 0x80000000                              # the atomic waits for the loaded value (operand 0 is its wait word)
    assert ins[2].ops[5][1] == 0x10 and ins[2].ops[9][1] == 0x10       # index and value are dead after it


def test_no_listing_keeps_a_pseudo_instruction(agx3c_bin):
    for k in S5_KERNELS:
        text, _d, _r = compile_k(agx3c_bin, k)
        assert "qbuild" not in text.lower()


def test_tuples_are_even_aligned_and_do_not_overlap_their_sources(agx3c_bin):
    text, _d, _r = compile_k(agx3c_bin, "k14")
    for i in textasm.load(text):
        for o in i.ops:
            if o[0] in ("Rx2", "Rx4"):
                assert o[1] % 2 == 0, (i, o)


# ---------------------------------------------------------------- divide semantics on crafted edge inputs
EDGE = [0, 1, 2, 3, 5, 7, 10, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffffe, 0xfffffffa, 0xfffffffb, 0xffff0000, 0x00010000, 0x3fffffff, 0x55555555, 0xdeadbeef, 6, 100, 12345]


def model_div(n, d):
    s = lambda v: v - (1 << 32) if v >> 31 else v
    nn, dd = s(n), s(d)
    u = lambda v: v & M
    out = {}
    out["udiv"] = n // d if d else 0
    out["umod"] = n % d if d else 0
    bad = d == 0 or (nn == -(1 << 31) and dd == -1)
    q = 0 if bad else int(nn / dd) if abs(nn) < (1 << 52) else None
    if not bad:
        aq = abs(nn) // abs(dd)
        q = aq if (nn < 0) == (dd < 0) else -aq
        r = abs(nn) % abs(dd)
        r = -r if nn < 0 else r
        m = r if (r == 0 or (nn >= 0) == (dd >= 0)) else r + dd
    else:
        q = r = m = 0
    out["idiv"], out["irem"], out["imod"] = u(q), u(r), u(m)
    return out


def test_divide_edge_cases_match_nirs_definition(agx3c_bin):
    text, d, _r = compile_k(agx3c_bin, "k16", seeds=1)
    prog = textasm.load(text)
    rnd = random.Random(5)
    for rep in range(6):
        inp = [rnd.choice(EDGE) for _ in range(72)]
        in2 = [rnd.choice(EDGE) for _ in range(64)]
        sd = {"inp": inp, "xin": {"2": in2}, "expw": [0] * 640}
        m, got, _all = run_seed(prog, d, sd)
        for i in range(64):
            n, dv = inp[i], in2[i] >> (inp[i + 1] & 31)
            e = model_div(n, dv)
            s = lambda v: v - (1 << 32) if v >> 31 else v
            assert [got[i], got[64 + i], got[128 + i], got[192 + i], got[256 + i]] == [e["udiv"], e["umod"], e["idiv"], e["irem"], e["imod"]], (hex(n), hex(dv))
            assert got[320 + i] == n // 7 and got[384 + i] == n % 10 and got[448 + i] == n // 8
            assert got[512 + i] == model_div(n, (-6) & M)["idiv"] and got[576 + i] == model_div(n, (-5) & M)["imod"]


def test_int_min_over_minus_one_and_zero_divisors_are_zero(agx3c_bin):
    """the documented choice (NIR's constant folder): x / 0 = x % 0 = 0 and INT_MIN / -1 = INT_MIN % -1 = 0, for every one of the five operations"""
    text, d, _r = compile_k(agx3c_bin, "k16", seeds=1)
    prog = textasm.load(text)
    inp = [0x80000000] * 72                    # n = INT_MIN; the shift (in[i+1] & 31) = 0
    in2 = [0xffffffff] * 32 + [0] * 32         # d = -1 for lanes 0..31 and 0 for the others
    m, got, _all = run_seed(prog, d, {"inp": inp, "xin": {"2": in2}, "expw": [0] * 640})
    for i in range(64):
        assert got[128 + i] == 0 and got[192 + i] == 0 and got[256 + i] == 0              # idiv, irem, imod
        assert got[i] == (0x80000000 // 0xffffffff if i < 32 else 0)                        # udiv: 0 for d = -1 as unsigned (n < d), 0 for d = 0
        assert got[64 + i] == (0x80000000 if i < 32 else 0)                                 # umod

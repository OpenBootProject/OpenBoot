# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Unit tests: float families (hand-computed)."""
from helpers import HEAD, STORE, run_out, f, unf


def prog(*body):
    return HEAD + ['lddev.14 r0, [u0 + r1]'] + list(body) + STORE + ['end']


def test_fadd_fsub_and_negate_modifier():
    inp = [f(1.5)] * 64
    assert run_out(prog('ldimm r2, 0x3e800000', 'op1020 R0, #0x0, R0, #0x10, R2, #0x10'), inp=inp)[0] == f(1.75)
    assert run_out(prog('ldimm r2, 0x3e800000', 'op1020 R0, #0x0, R0, #0x10, R2, #0x12'), inp=inp)[0] == f(1.25)   # #0x2 = negate src2


def test_fmul_flushes_denormal_inputs():
    # render reference 11.4: d * 2 gives 0, d + n gives n
    den = 0x00000001
    assert run_out(prog('ldimm r2, 0x40000000', 'op3312 R0, #0x0, R0, #0x10, R2, #0x10'), inp=[den] * 64)[0] == 0
    assert run_out(prog('ldimm r2, 0x3f800000', 'op1020 R0, #0x0, R0, #0x10, R2, #0x10'), inp=[den] * 64)[0] == f(1.0)


def test_fma_is_fused():
    # (1 + 2^-23)^2 - (1 + 2^-22) = 2^-46 with one rounding, 0 with two
    a = 0x3f800001
    c = unf(0xbf800002)
    assert c == -(1 + 2.0 ** -22)
    out = run_out(prog('op12715 R2, #0x0, #0x3f800001', 'op12715 R4, #0x0, #0xbf800002', 'op2212 R0, #0x0, R0, #0x10, R2, #0x10, R4, #0x10'), inp=[a] * 64)[0]
    assert unf(out) == 2.0 ** -46


def test_min_max_ignore_nan():
    nan = 0x7fc00000
    inp = [f(1.0), f(-2.0), nan, f(0.5)] * 16
    mx = run_out(prog('ldimm r2, 0x3f000000', 'op10605 R0, #0x0, #0x7, R0, #0x10, R2, #0x10, R0, #0x10, R2, #0x10'), inp=inp)[:4]
    mn = run_out(prog('ldimm r2, 0x3f000000', 'op10605 R0, #0x0, #0x3, R0, #0x10, R2, #0x10, R0, #0x10, R2, #0x10'), inp=inp)[:4]
    assert [unf(x) for x in mx] == [1.0, 0.5, 0.5, 0.5]
    assert [unf(x) for x in mn] == [0.5, -2.0, 0.5, 0.5]


def test_conversions():
    assert run_out(prog('op12104 R0, #0x0, #0x5, #0x0, R0, #0x20'), inp=[0xffffffff] * 64)[0] == f(-1.0)       # s32
    assert run_out(prog('op12104 R0, #0x0, #0x4, #0x0, R0, #0x20'), inp=[0xffffffff] * 64)[0] == f(4294967296.0)  # u32 rounds up
    inp = [f(1.9), f(-1.9), 0x7fc00000, f(3e9)] * 16
    out = run_out(prog('op10225 R0, #0x0, #0x5, #0x1, R0, #0x20'), inp=inp)[:4]
    assert out == [1, 0xffffffff, 0, 0x7fffffff]                                                                # trunc, NaN -> 0, saturate


def test_approximations_within_one_ulp_and_denormal_to_inf():
    out = run_out(prog('op3680 R0, #0x0, R0, #0x10'), inp=[f(4.0), 0x00000001, f(0.0), f(-8.0)] * 16)[:4]
    assert out[0] == f(0.25) and out[1] == 0x7f800000 and out[2] == 0x7f800000 and out[3] == f(-0.125)

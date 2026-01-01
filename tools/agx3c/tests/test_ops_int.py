# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Unit tests per instruction family: integer. Expectations are computed by hand."""
from helpers import HEAD, STORE, run_out


def prog(*body):
    return HEAD + ['lddev.14 r0, [u0 + r1]'] + list(body) + STORE + ['end']


def test_ldimm_and_rld_iota():
    out = run_out(HEAD + ['ldimm r0, 0x12345678'] + STORE + ['end'])
    assert out == [0x12345678] * 32
    assert run_out(HEAD + ['rld r0, sr23'] + STORE + ['end']) == list(range(32))


def test_iadd_plain_and_shift_field():
    # op11082 rd = a + (b << N), N = modifier >> 8 (reference 7.2); in[i] = i
    p = prog('ldimm r2, 3', 'op11082 R0, #0x0, R0, #0x20, R2, #0x10')
    assert run_out(p) == [i + 3 for i in range(32)]
    p = prog('ldimm r2, 3', 'op11082 R0, #0x0, R0, #0x20, R2, #0x410')       # N = 4: a + 3 * 16
    assert run_out(p) == [i + 48 for i in range(32)]


def test_iadd_imm8_form_with_shift_and_truncation():
    # op11079 rd = imm8 + (a << N); imm 1000 truncates to 232 (reference 1.6)
    assert run_out(prog('op11079 R0, #0x0, #5, R0, #0x10')) == [i + 5 for i in range(32)]
    assert run_out(prog('op11079 R0, #0x0, #0x0, R0, #0x210')) == [i << 2 for i in range(32)]
    assert run_out(prog('op11079 R0, #0x0, #1000, R0, #0x10')) == [i + 232 for i in range(32)]


def test_isub_imul_imad():
    assert run_out(prog('ldimm r2, 100', 'op12592 R0, #0x0, R2, #0x10, R0, #0x10')) == [100 - i for i in range(32)]
    assert run_out(prog('ldimm r2, 7', 'op11756 R0, #0x0, R0, #0x10, R2, #0x10, #0x0')) == [7 * i for i in range(32)]
    assert run_out(prog('ldimm r2, 7', 'ldimm r3, 9', 'op11757 R0, #0x0, R0, #0x10, R2, #0x10, R3, #0x10')) == [7 * i + 9 for i in range(32)]


def test_wraparound():
    out = run_out(prog('ldimm r2, 0xffffffff', 'op11082 R0, #0x0, R0, #0x10, R2, #0x10'), inp=[5] * 64)
    assert out == [4] * 32


def test_logic():
    inp = [0xf0f0f0f0] * 64
    assert run_out(prog('ldimm r2, 0xff00ff00', 'op443 R0, #0x0, R0, #0x10, R2, #0x10'), inp=inp)[0] == 0xf000f000
    assert run_out(prog('ldimm r2, 0xff00ff00', 'op14496 R0, #0x0, R0, #0x10, R2, #0x10'), inp=inp)[0] == 0xfff0fff0
    assert run_out(prog('ldimm r2, 0xff00ff00', 'op17880 R0, #0x0, R0, #0x10, R2, #0x10'), inp=inp)[0] == 0x0ff00ff0


def test_shifts_saturate_and_are_not_masked():
    # hw_proven (#35): amounts >= 32 give 0 (shl, lshr) or sign fill (ashr)
    inp = [0x80000001] * 64
    for amt, shl, lshr, ashr in ((1, 2, 0x40000000, 0xc0000000), (31, 0x80000000, 1, 0xffffffff), (32, 0, 0, 0xffffffff), (33, 0, 0, 0xffffffff)):
        assert run_out(prog('ldimm r2, %d' % amt, 'op15312 R0, #0x0, #0x0, R0, #0x10, R2, #0x10, #0x20'), inp=inp)[0] == shl
        assert run_out(prog('ldimm r2, %d' % amt, 'op17166 R0, #0x0, #0x0, R0, #0x10, R2, #0x10, #0x20'), inp=inp)[0] == lshr
        assert run_out(prog('ldimm r2, %d' % amt, 'op16959 R0, #0x0, R0, #0x10, R2L, #0x10'), inp=inp)[0] == ashr


def test_immediate_shifts_and_bitfield_extract():
    inp = [0x12345678] * 64
    assert run_out(prog('op15311 R0, #0x0, #0x0, R0, #0x10, #4, #0x20'), inp=inp)[0] == 0x23456780
    assert run_out(prog('op16957 R0, #0x0, R0, #0x10, #4'), inp=[0x80000000] * 64)[0] == 0xf8000000
    # extract_bits(a, 3, 9) = op17165 R9, #0, #0, R3, #0x20, #3, #9 (reference 7.5): (a >> 3) & 0x1ff
    assert run_out(prog('op17165 R0, #0x0, #0x0, R0, #0x10, #3, #9'), inp=inp)[0] == (0x12345678 >> 3) & 0x1ff


def test_half_registers_zero_and_widen():
    # op575 zeroes the high half, a half load writes only its half; reading R2 then sees both halves
    p = HEAD + ['ldimm r2, 0xdeadbeef', 'op14981 R2L, #0x0, SR_LOCAL_X, #0x0', 'op575 R2H, #0x0', 'copy r0, r2'][:3] + ['op606 R0, #0x0, R2, #0x10'] + STORE + ['end']
    p = [l for l in p]
    out = run_out(p)
    assert out == [i for i in range(32)]     # high half zeroed, low half = local x


def test_compare_select_codes():
    inp = [0xfffffffe, 5, 0x10, 0x7fffffff] * 16
    def sel(cc):
        return run_out(prog('ldimm r2, 5', 'op12297 R0, #0x0, #%d, R0, #0x20, R2, #0x20, #0x1, #0x0' % cc), inp=inp)[:4]
    assert sel(0x9) == [0, 0, 0, 0]        # unsigned <
    assert sel(0xa) == [1, 0, 1, 1]        # unsigned >
    assert sel(0xc) == [0, 1, 0, 0]        # ==
    assert sel(0xd) == [1, 0, 0, 0]        # signed <
    assert sel(0xe) == [0, 0, 1, 1]        # signed >


def test_isel_cond_reg_against_immediate():
    # op12290: rd = (cond cc imm) ? x : y with the condition in any register (hw_proven)
    out = run_out(prog('ldimm r2, 77', 'op12290 R0, #0x0, #0xc, R1, #0x20, #0x3, R0, #0x20, R2, #0x10'))
    assert out == [77 if i != 3 else 3 for i in range(32)]


def test_imad_imm():
    assert run_out(prog('ldimm r3, 100', 'op11754 R0, #0x0, R0, #0x10, #7, R3, #0x10')) == [i * 7 + 100 for i in range(32)]

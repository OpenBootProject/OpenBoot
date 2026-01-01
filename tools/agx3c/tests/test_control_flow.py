# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Execution-mask stack, nest numbers, loops, break, early return (reference 1.2 and 6)."""
from helpers import HEAD, STORE, run_out

IN = [(i * 5 + 3) % 13 for i in range(64)]
POP = 'op597 #0x22200000000, #%d'
LD = ['lddev.14 r0, [u0 + r1]']


def ref(x):
    return x


def test_if_else_two_scopes_on_one_flag():
    # reference 6.1: else = a second scope with op603 on the unchanged flag
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0xa, R0, #0x20, #5', 'op602 #0x0, FLAG0, #0x1', 'op11079 R0, #0x0, #100, R0, #0x10', POP % 1,
                     'op603 #0x0, FLAG0, #0x1', 'op11079 R0, #0x0, #7, R0, #0x10', POP % 1] + STORE + ['end']
    assert run_out(p, inp=IN) == [x + 100 if x > 5 else x + 7 for x in IN[:32]]


def test_store_inside_the_scope_leaves_other_lanes_untouched():
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0xa, R0, #0x20, #5', 'op602 #0x0, FLAG0, #0x1', 'op11079 R0, #0x0, #1, R0, #0x10'] + STORE + [POP % 1, 'end']
    assert run_out(p, inp=IN) == [x + 1 if x > 5 else 0xdeadbeef for x in IN[:32]]


def test_nested_scopes_with_the_inner_compare_under_the_outer_mask():
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0xa, R0, #0x20, #3', 'op602 #0x0, FLAG0, #0x1', 'op11079 R0, #0x0, #5, R0, #0x10',
                     'op11169 FLAG0, #0x0, #0x9, R0, #0x20, #15', 'op602 #0x0, FLAG0, #0x2', 'op11079 R0, #0x0, #200, R0, #0x10', POP % 2, POP % 1] + STORE + ['end']
    def r(x):
        if x > 3:
            x += 5
            if x < 15:
                x += 200
        return x
    assert run_out(p, inp=IN) == [r(x) for x in IN[:32]]


def test_jump_skips_when_no_lane_is_active():
    # op482 jumps when NO lane is active (not taken here: lanes are active), op478 when ANY lane is
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0xa, R0, #0x20, #100', 'op602 #0x0, FLAG0, #0x1', 'op482 #0x0, @L', 'op11079 R0, #0x0, #99, R0, #0x10', 'L:', POP % 1] + STORE + ['end']
    assert run_out(p, inp=IN) == IN[:32]           # no lane has x > 100: the arm is skipped
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0xa, R0, #0x20, #5', 'op602 #0x0, FLAG0, #0x1', 'op478 #0x0, @L', 'op11079 R0, #0x0, #100, R0, #0x10', 'L:',
                     'op11079 R0, #0x0, #1, R0, #0x10', POP % 1] + STORE + ['end']
    assert run_out(p, inp=IN) == [x + 1 if x > 5 else x for x in IN[:32]]      # any lane active: the jump skips the +100


def test_divergent_do_while_loop():
    # reference 6.2 shape: s = 0, j = 0; do { s += 1; j += 1 } while (j < x)  => s = max(x, 1); lanes leave the loop with op598 (flag false)
    inp = [i % 9 for i in range(64)]
    p = HEAD + LD + ['op574 R2, #0x0', 'op574 R3, #0x0', 'op602 #0x0, FLAGTRUE, #0x1', 'TOP:', 'op11079 R2, #0x0, #1, R2, #0x10', 'op11079 R3, #0x0, #1, R3, #0x10',
                     'op11170 FLAG0, #0x0, #0xd, R3, #0x20, R0, #0x20', 'op598 #0x0, FLAG0, #0x1', 'op478 #0x0, @TOP', POP % 1, 'stdev.10 [u2 + r1], r2', 'end']
    assert run_out(p, inp=inp) == [max(x, 1) for x in inp[:32]]


def test_loop_with_two_breaks():
    inp = [i % 13 for i in range(64)]
    p = HEAD + LD + ['op574 R2, #0x0', 'op574 R3, #0x0', 'op602 #0x0, FLAGTRUE, #0x1', 'TOP:', 'op11170 FLAG0, #0x0, #0xc, R3, #0x20, R0, #0x20', 'op599 #0x0, FLAG0, #0x1',
                     'op11079 R3, #0x0, #1, R3, #0x10', 'op11082 R2, #0x0, R2, #0x10, R3, #0x20', 'op11169 FLAG0, #0x0, #0xe, R3, #0x20, #5', 'op599 #0x0, FLAG0, #0x1', 'op478 #0x0, @TOP',
                     POP % 1, 'stdev.10 [u2 + r1], r2', 'end']
    def r(x):
        m = min(x, 6)
        return m * (m + 1) // 2
    assert run_out(p, inp=inp) == [r(x) for x in inp[:32]]


def test_break_inside_an_if_leaves_the_loop_for_good(monkeypatch):
    # lanes that break inside an inner scope must not come back at that scope's pop (a stream in the depth numbering: the stack model)
    monkeypatch.setenv('AGX3_INTERP_CF', 'stack')
    inp = [i % 5 for i in range(64)]
    p = HEAD + LD + ['op574 R2, #0x0', 'op574 R3, #0x0', 'op602 #0x0, FLAGTRUE, #0x1', 'TOP:', 'op11079 R3, #0x0, #1, R3, #0x10',
                     'op11169 FLAG0, #0x0, #0xc, R3, #0x20, #3', 'op602 #0x0, FLAG0, #0x2', 'op599 #0x0, FLAGTRUE, #0x1', POP % 2,
                     'op11079 R2, #0x0, #1, R2, #0x10', 'op11170 FLAG0, #0x0, #0xe, R3, #0x20, R0, #0x20', 'op599 #0x0, FLAG0, #0x1', 'op478 #0x0, @TOP',
                     POP % 1, 'stdev.10 [u2 + r1], r2', 'end']
    # lane with x: counts trips until j = 3 (break) or j > x: trips = min(x, 2) ... computed by simulation
    def r(x):
        j = s = 0
        while True:
            j += 1
            if j == 3:
                break
            s += 1
            if j > x:
                break
        return s
    assert run_out(p, inp=inp) == [r(x) for x in inp[:32]]


def test_early_return_retires_lanes_and_leaves_the_scope():
    # cf_ret shape (hardware PASS): three guarded returns, then the common path
    inp = IN
    p = HEAD + LD + ['op11169 FLAG0, #0x0, #0x9, R0, #0x20, #3', 'op602 #0x0, FLAG0, #0x1', 'ldimm r2, 111', 'stdev.10 [u2 + r1], r2', 'op595 #0x22200000000, FLAGTRUE, #0x1', 'op482 #0x0, @END',
                     'op11169 FLAG0, #0x0, #0xc, R0, #0x20, #7', 'op602 #0x0, FLAG0, #0x1', 'ldimm r2, 222', 'stdev.10 [u2 + r1], r2', 'op595 #0x22200000000, FLAGTRUE, #0x1',
                     'ldimm r2, 3', 'op11756 R0, #0x0, R2, #0x10, R0, #0x10, #0x0', 'stdev.10 [u2 + r1], r0', 'END:', POP % 2, POP % 1, 'end']
    assert run_out(p, inp=inp) == [111 if x < 3 else 222 if x == 7 else x * 3 for x in inp[:32]]


def test_pop_of_a_scope_that_is_not_on_the_stack_does_nothing():
    p = HEAD + LD + [POP % 2, POP % 1, 'op11079 R0, #0x0, #1, R0, #0x10'] + STORE + ['end']
    assert run_out(p, inp=IN) == [x + 1 for x in IN[:32]]


def test_partial_simdgroup_runs_only_the_threads_of_the_group():
    # 20 threads in a group of 32 lanes: lanes 20..31 never execute (they must not write)
    out = run_out(HEAD + ['ldimm r0, 7'] + STORE + ['end'], grid=(20, 1, 1), local=(20, 1, 1), nout=32)
    assert out == [7] * 20 + [0xdeadbeef] * 12


def test_hang_is_detected():
    import pytest
    from tools.agx3c.interp.errors import Hang
    p = HEAD + ['op602 #0x0, FLAGTRUE, #0x1', 'TOP:', 'op478 #0x0, @TOP', 'end']
    with pytest.raises(Hang):
        run_out(p)

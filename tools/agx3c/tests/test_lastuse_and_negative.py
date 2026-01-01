# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Last-use modifier (#0x10: the register reads 0 afterwards), strict mode, and the kernels that failed on hardware for exactly that reason (hardware fact)."""
import json
import os

import pytest
from helpers import HEAD, run, run_out, SENT
from tools.agx3c.interp import ktab, lastuse, runner, textasm
from tools.agx3c.interp.errors import Hang, MemFault, Undefined

DATA = os.path.join(os.path.dirname(__file__), 'data')
RAW = json.load(open(os.path.join(DATA, 'raw_lastuse_kernels.json')))


def test_register_reads_zero_after_its_last_use_read():
    # r2 = 5; r0 = r2 (last use #0x10); r3 = r2 + r2 reads 0 + 0; out = r3
    p = HEAD + ['ldimm r2, 5', 'op606 R0, #0x0, R2, #0x10', 'op11082 R3, #0x0, R2, #0x20, R2, #0x20', 'stdev.10 [u2 + r1], r3', 'end']
    assert run_out(p)[0] == 0
    p = HEAD + ['ldimm r2, 5', 'op606 R0, #0x0, R2, #0x20', 'op11082 R3, #0x0, R2, #0x20, R2, #0x20', 'stdev.10 [u2 + r1], r3', 'end']
    assert run_out(p)[0] == 10           # the same program with the first read kept


def test_the_destination_overwrite_ends_the_value_without_zeroing_the_result():
    # rd = rd + x reads rd with #0x10 (Apple's code); the new value must survive the drop
    p = HEAD + ['ldimm r2, 5', 'ldimm r3, 7', 'op11082 R2, #0x0, R2, #0x10, R3, #0x20', 'stdev.10 [u2 + r1], r2', 'end']
    assert run_out(p)[0] == 12


def test_a_write_makes_the_register_readable_again():
    p = HEAD + ['ldimm r2, 5', 'op606 R0, #0x0, R2, #0x10', 'ldimm r2, 9', 'op606 R3, #0x0, R2, #0x20', 'stdev.10 [u2 + r1], r3', 'end']
    assert run_out(p)[0] == 9


def test_halves_are_dropped_separately():
    p = HEAD + ['ldimm r2, 0x00050003', 'op606 R0, #0x0, R2L, #0x10', 'op606 R3, #0x0, R2, #0x20', 'stdev.10 [u2 + r1], r3', 'end']
    assert run_out(p)[0] == 0x00050000        # the low half was dropped, the high half is still 5


def test_strict_mode_flags_a_read_after_last_use():
    p = HEAD + ['ldimm r2, 5', 'op606 R0, #0x0, R2, #0x10', 'op606 R3, #0x0, R2, #0x20', 'stdev.10 [u2 + r1], r3', 'end']
    m, out = run(p, strict=True)
    assert m.violations, 'strict mode must flag the second read of r2'
    v = m.violations[0]
    assert v.reg == 'R2' and v.pc == 3 and v.drop_pc == 2
    m, out = run(p, strict=False)
    assert not m.violations                     # without strict mode nothing is recorded (the semantics are the same)
    assert [x[2] for x in lastuse.lint(textasm.load(p))] == [3]       # the static lint agrees


def test_strict_mode_is_quiet_on_correct_code():
    p = HEAD + ['ldimm r2, 5', 'op606 R0, #0x0, R2, #0x20', 'op606 R3, #0x0, R2, #0x10', 'stdev.10 [u2 + r1], r3', 'end']
    m, out = run(p, strict=True)
    assert not m.violations and lastuse.lint(textasm.load(p)) == []


def test_register_126_cannot_be_read_by_alu_ops_but_can_be_written():
    # reference 1.3: R126 written-not-read PASS, R126 read FAIL (a store of it stores nothing: tested with the memory tests)
    p = HEAD + ['ldimm r126, 5', 'ldimm r2, 1', 'end']
    run(p)
    with pytest.raises(Undefined):
        run(HEAD + ['op606 R0, #0x0, R126, #0x20', 'end'])


@pytest.mark.parametrize('name', ['isel', 'perf_chk_fma8', 'perf_chk_fma8_d0'])
def test_kernels_that_failed_on_hardware_are_flagged_and_reproduce_their_wrong_output(name):
    """The generator text before lint_lastuse.fix_lines marks every read #0x10. isel failed 5x on hardware with `[0] got 0x13579bdf expected 0x00000000, 64 of 64 words wrong`
    (the dropped index r1 makes every lane store to out[0]); the fma chains stored exactly 0 in all lanes (hardware fact)."""
    k = ktab.by_name()[name]
    prog = textasm.load(RAW[name])
    assert lastuse.lint(prog), 'the static lint must flag it'
    m, out = runner.run_kernel(k, strict=True, prog=prog)
    assert m.violations, 'strict mode must flag it'
    wrong, first, stray = runner.compare(k, out)
    assert wrong == 64
    if name == 'isel':
        assert out[0] == 0x13579bdf and all(w == SENT for w in out[1:64])
    else:
        assert out[:64] == [0] * 64


@pytest.mark.parametrize('name,exc', [('cf_loop_var', Hang), ('cf_loop_nest599', Hang), ('cf_loopif_m0', Hang), ('cf_apple_m20', MemFault)])
def test_loops_whose_counter_was_dropped_hang_like_the_hardware(name, exc):
    """hardware fact: the loop counter / bound read with #0x10 inside the loop is 0 on the second trip, the loop never ends (hardware: TIMEOUT / HANG, cf_apple_m20 HANG_FAULT:
    its load address is dropped too, which faults here)"""
    k = ktab.by_name()[name]
    prog = textasm.load(RAW[name])
    assert lastuse.lint(prog)
    with pytest.raises(exc):
        runner.run_kernel(k, prog=prog)


def test_the_assembled_hardware_passed_table_is_clean_except_the_documented_false_alarms():
    """lint_lastuse's allow-list (MASKED_PATHS): cf_ret and cf_br_f_lt read a register in the arm that the returned lanes cannot enter (hardware fact)"""
    from tools.agx3c.interp import decoder
    V = json.load(open(os.path.join(DATA, 'hw_verdicts.json')))
    flagged = set()
    for k in ktab.load():
        d = V.get(k.name, {})
        if not (d.get('PASS') or d.get('RETRY_PASS')):
            continue
        try:
            if lastuse.lint(decoder.decode(k.code)):
                flagged.add(k.name)
        except KeyError:
            pass                                # an instruction without an operand layout (the 19 documented blockers)
    assert flagged == {'cf_ret', 'cf_br_f_lt'}

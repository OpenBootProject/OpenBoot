# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Decoder: the worked byte examples of the ISA reference (section 6 and 7.9) and the kernel table."""
import pytest
from tools.agx3c.interp import decoder, ktab
from tools.agx3c.interp.decoder import decode_one
from tools.agx3c.interp.insn import Insn

M64 = (1 << 64) - 1


def d(hexs):
    b = bytes.fromhex(hexs)
    i = decode_one(b, 0)
    assert i.length == len(b), (hexs, i)
    return i


def test_reference_6_1_guard_and_if():
    i = d('0a052b8006000702 0000'.replace(' ', ''))                       # op11169 FLAG0, #0x0, #0xc, R2, #0x10, #0x0   (c_loop_guard@92)
    assert (i.op, i.ops) == (11169, [('FLAG', 0), ('#', 0), ('#', 0xc), ('R', 2), ('#', 0x10), ('#', 0)])
    i = d('1e00000e')                                                    # op602 #0x0, FLAG0, #0x1
    assert (i.op, i.ops) == (602, [('#', 0), ('FLAG', 0), ('#', 1)])
    i = d('be40190e000000000000')                                        # op482 #0x0, #0x52  -> jump +82
    assert (i.op, i.ops) == (482, [('#', 0), ('#', 0x52)])
    i = d('5e63400e')                                                    # op595 #0x22200000000, FLAGTRUE, #0x1
    assert (i.op, i.ops) == (595, [('#', 0x22200000000), ('FLAGTRUE', 0), ('#', 1)])
    i = d('1e00020e')                                                    # op603 #0x0, FLAG0, #0x1   (c2_bench_alu_g64@112; 602 and 603 differ in bit 1 of byte 2)
    assert (i.op, i.ops) == (603, [('#', 0), ('FLAG', 0), ('#', 1)])


def test_reference_6_2_loop_while():
    i = d('fe00000e')                                                    # op598 #0x0, FLAG0, #0x0 style (c_while@204 is `op598 #0x0, FLAG0, #0x2` = fe00020e in the same family)
    assert i.op == 598 and i.ops[1] == ('FLAG', 0)
    i = d('5e3ff31e1f00ffc7ff7f')                                        # op478 #0x0, #-84? the reference shows c_while@208 `5e 3f f3 1e 1f 00 ff c7 ff 7f`
    assert i.op == 478 and (i.ops[1][1] - (1 << 64)) % 2 == 0
    i = d('3e03400e')                                                    # op597 #0x22200000000, #0x1
    assert (i.op, i.ops) == (597, [('#', 0x22200000000), ('#', 1)])
    i = d('fe00020e')                                                    # op599 #0x0, FLAG0, #0x2   (c_atom_cmpx_loop@124)
    assert (i.op, i.ops) == (599, [('#', 0), ('FLAG', 0), ('#', 2)])


def test_reference_jump_displacements_are_signed_from_the_jump_start():
    # section 1.2 / 6.3: `5e 6f f9 1e 1f 00 ff c7 ff 7f` (c_atom_cmpx_loop@128:5e6ff91e1f00ffc7ff7f) is a backward jump; `be 40 19 0e ...` is +82
    back = d('5e6ff91e1f00ffc7ff7f')
    assert back.op == 478 and back.ops[1][1] >> 63 == 1
    disp = back.ops[1][1] - (1 << 64)
    assert disp < 0 and disp % 2 == 0
    # the capture's worked values: -34 (`de 7f f9 1e ...`), -48 (`5e 4f f9 1e ...`), +48 (`3e 40 13 0e ...`)
    assert d('de7ff91e1f00ffc7ff7f').ops[1][1] == (-34) & M64
    assert d('5e4ff91e1f00ffc7ff7f').ops[1][1] == (-48) & M64
    assert d('3e40130e000000000000').ops[1][1] == 48


def test_reference_basic_forms():
    assert d('1ca01006').ops == [('R', 1), ('#', 0x100000), ('SR_TP_IN_GRID_X', 0), ('#', 0)]       # rld r1, sr23 (`1c a0 10 06`, section 1.5)
    assert d('0e000000').op == 706 and d('0600').op == 14404
    i = d('2c81031a2000a00a0000'.replace(' ', ''))                       # c_atom_cmpx_loop@78: op12715 R2, #0x80000000, #0x1
    assert (i.op, i.ops) == (12715, [('R', 2), ('#', 0x80000000), ('#', 1)])
    i = d('27 06 04 1a 21 00 a3 02 08 81 01 00'.replace(' ', ''))         # plain iadd32 `27 06 04 1a 21 00 a3 02 08 81 01 00` (section 7.2, gpu-real-g1-1)
    assert i.op == 11082 and i.ops[0] == ('R', 0) and i.ops[2][0] == 'R'


def test_bl_is_recognised_but_has_no_semantics():
    i = d('fe3fdb1e1f00ffc7ff7f')                                        # bl -146 (c_call@210): outside the subset
    assert i.op == 469 and i.length == 10
    from tools.agx3c.interp.machine import OPS
    assert 469 not in OPS


def test_every_kernel_of_the_table_decodes_to_an_end_terminated_stream():
    bad = []
    for k in ktab.load():
        try:
            p = decoder.decode(k.code)
            assert p[-1].op == 706 and sum(i.length for i in p) == len(k.code)
        except decoder.DecodeError as e:
            bad.append((k.name, str(e)))
    assert not bad, bad


def test_text_and_bytes_agree_for_the_copy_kernel():
    from tools.agx3c.interp import textasm
    k = ktab.by_name()['copy']
    from_bytes = [(i.op, i.ops) for i in decoder.decode(k.code)]
    from_text = [(i.op, i.ops) for i in textasm.load(['rld r1, sr23', 'lddev.14 r0, [u0 + r1]', 'stdev.10 [u2 + r1], r0', 'end'])]
    assert from_bytes == from_text


def test_worked_byte_examples_execute():
    """decode + execute a program made only of the reference's worked bytes: rld r1; FLAG0 = (r1 == 0); push scope 1; bn (no lane active -> not taken: lane 0 is active); pop; end"""
    from tools.agx3c.interp import runner  # noqa: F401  (registers the semantics)
    from tools.agx3c.interp.machine import Machine
    code = bytes.fromhex('1ca01006' + '0a032b80060007020000' + '1e00000e' + 'be40190e000000000000' + '3e03400e' + '0e000000')
    prog = decoder.decode(code)
    assert [i.op for i in prog] == [14980, 11169, 602, 482, 597, 706]
    m = Machine(prog, grid=(32, 1, 1), local=(32, 1, 1))
    tr = []
    m.trace = tr.append
    m.run()
    sg = m.simds_done[0]
    assert sg.flags[0] == 1 and sg.mask == 0xffffffff and sg.stack == []
    assert tr[2]['mask'] == 1 and tr[3]['pc'] == tr[2]['pc'] + 4             # the jump was not taken

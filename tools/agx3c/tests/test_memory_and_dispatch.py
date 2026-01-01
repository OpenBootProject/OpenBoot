# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Device memory forms, sub-word and vector access, atomics, simd reductions, threadgroup memory + barrier, special registers over several groups."""
import pytest
from helpers import HEAD, STORE, run, run_out, SENT
from tools.agx3c.interp.errors import MemFault, Unsupported


def test_vector_loads_and_stores_use_the_element_size_as_stride():
    # op13582 128-bit load R4..R7 = in[4*tid .. 4*tid+3]; op17360 stores the quad back to out[4*tid ..]
    inp = list(range(256))
    p = HEAD + ['op13582 R4_R5_R6_R7, #0x0, #0x200008f2, U0/8, #0x0, R1, #0x0, #0x0, #0x10', 'op17360 R4_R5_R6_R7, #0x10, #0x200008f2, U2/8, #0x0, R1, #0x10, #0x0, #0x10', 'end']
    out = run_out(p, inp=inp, nout=128)
    assert out[:8] == [0, 1, 2, 3, 4, 5, 6, 7] and out[124:128] == [124, 125, 126, 127]


def test_64bit_load_store_and_byte_offset():
    inp = [10 + i for i in range(64)]
    p = HEAD + ['op13564 R2_R3, #0x0, #0x20000832, U0/8, #0x0, R1, #0x0, #0x0, #0x8', 'op17342 R2_R3, #0x10, #0x20000832, U2/8, #0x0, R1, #0x10, #0x0, #0x8', 'end']
    out = run_out(p, inp=inp, nout=64)
    assert out[:6] == [10, 11, 12, 13, 14, 15]
    p = HEAD + ['op13555 R0, #0x0, #0x20000812, U0/8, #0x0, R1, #0x0, #0x4, #0x4'] + STORE + ['end']     # in[idx + 1]: byte offset 4
    assert run_out(p, inp=inp)[:3] == [11, 12, 13]


def test_subword_loads_write_only_their_half_and_stores_write_only_their_bytes():
    inp = [0x04030201, 0x08070605] * 32
    p = HEAD + ['ldimm r2, 0xdeadbeef', 'op13519 R2L, #0x0, #0x20000810, U0/8, #0x0, R1, #0x0, #0x0, #0x1'] + ['stdev.10 [u2 + r1], r2', 'end']
    out = run_out(p, inp=inp)
    assert out[:4] == [0xdead0001, 0xdead0002, 0xdead0003, 0xdead0004]
    p = HEAD + ['ldimm r2, 0x11223344', 'op17297 R2L, #0x10, #0x20000810, U2/8, #0x0, R1, #0x10, #0x0, #0x1', 'end']
    raw = bytes(run(p, nout=8)[0].area[:8])
    assert raw == bytes([0x44] * 8)


def test_store_of_data_register_126_stores_nothing_and_does_not_fault():
    # reference 1.3: reading R126 as store data stores nothing
    p = HEAD + ['ldimm r2, 5', 'op17333 R126, #0x10, #0x20000812, U2/8, #0x0, R1, #0x10, #0x0, #0x4', 'end']
    assert run_out(p) == [SENT] * 32


def test_fault_outside_mapped_memory():
    p = HEAD + ['ldimm r2, 0x7ffffff0', 'op13555 R0, #0x0, #0x20000812, U0/8, #0x0, R2, #0x0, #0x0, #0x4', 'end']
    with pytest.raises(MemFault):
        run_out(p)


def test_device_atomics_in_lane_order():
    # per-lane atomic add on out[0] (uniform address through op10918 needs a value per lane, ascending lane order)
    p = HEAD + ['lddev.14 r0, [u0 + r1]', 'op10918 #0x0, #0x20040200, U2/8, #0x0, #0x0, #0x0, #0x1, R0, #0x10', 'end']
    m, out = run(p, inp=[1] * 64, nout=4)
    assert out[0] == (SENT + 32) & 0xffffffff
    p = HEAD + ['lddev.14 r0, [u0 + r1]', 'op10914 #0x0, #0x20040207, U2/8, #0x0, R1, #0x10, #0x0, #0x4, R0, #0x10', 'end']       # smax per lane at out[tid]
    m, out = run(p, inp=[0xfffffffe] * 64, nout=4)
    assert out[:2] == [0xfffffffe, 0xfffffffe]            # smax(0xdeadbeef (negative), -2) = -2


def test_simd_reduction_over_active_lanes():
    p = HEAD + ['lddev.14 r0, [u0 + r1]', 'op17026 R0, #0x0, R0, #0x10'] + STORE + ['end']
    assert run_out(p) == [sum(range(32))] * 32
    p = HEAD + ['lddev.14 r0, [u0 + r1]', 'op11169 FLAG0, #0x0, #0xa, R0, #0x20, #3', 'op602 #0x0, FLAG0, #0x1', 'op17066 R0, #0x0, R0, #0x10'] + STORE + ['op597 #0x22200000000, #1', 'end']
    out = run_out(p)
    assert out[:4] == [SENT, SENT, SENT, SENT] and out[4:] == [4] * 28      # umin over the lanes with in > 3


def test_threadgroup_memory_and_barrier_across_simdgroups():
    # 64 threads = 2 simdgroups: tg[tid] = in[tid]; barrier; out[tid] = tg[63 - tid]
    inp = [100 + i for i in range(64)]
    p = HEAD + ['op14981 R4L, #0x0, SR_LOCAL_X, #0x0', 'op575 R4H, #0x0', 'lddev.14 r0, [u0 + r1]',
                'op14209 R0, #0x10, #0x20000812, U4/2, #0x0, R4L, #0x0, #0x0, #0x4', 'op466 #0x0, #0x1114, #0x0', 'ldimm r5, 63',
                'op12592 R6, #0x0, R5, #0x10, R4, #0x10', 'op13237 R2, #0x0, #0x20000812, U4/2, #0x0, R6L, #0x10, #0x0, #0x4', 'stdev.10 [u2 + r1], r2', 'end']
    out = run_out(p, inp=inp, grid=(64, 1, 1), local=(64, 1, 1), tgmem=256)
    assert out == [inp[63 - i] for i in range(64)]


def test_special_registers_over_a_2d_dispatch_with_several_groups():
    # grid 8x4 threads in groups of 4x2: each thread stores lx + 16 * ly at its linear grid index
    lines = ['op14980 R1, #0x0, SR_TP_IN_GRID_X, #0x0', 'op14980 R2, #0x0, SR_TP_IN_GRID_Y, #0x0', 'op14980 R3, #0x0, SR_TG_X, #0x0', 'op14980 R4, #0x0, SR_TG_Y, #0x0',
             'op14981 R5L, #0x0, SR_LOCAL_X, #0x0', 'op575 R5H, #0x0', 'op14981 R6L, #0x0, SR_LOCAL_Y, #0x0', 'op575 R6H, #0x0',
             # linear id of the thread in the grid: y * 8 + x
             'op11079 R7, #0x0, #0, R2, #0x310', 'op11082 R0, #0x0, R7, #0x20, R1, #0x10']
    # R2 << 3 + R1 -> y*8 + x, then out[word] = [x, y, gx, gy, lx, ly] packed 4 bits each
    lines += ['op11079 R8, #0x0, #0, R3, #0x10', 'op11082 R9, #0x0, R8, #0x20, R4, #0x410',
              'op11082 R10, #0x0, R5, #0x10, R6, #0x410', 'stdev.10 [u2 + r0], r10', 'end']
    m, out = run(lines, grid=(8, 4, 1), local=(4, 2, 1), nout=32)
    # lx + 16 * ly for every (x, y): lx = x % 4, ly = y % 2
    assert out == [(x % 4) + 16 * (y % 2) for y in range(4) for x in range(8)]

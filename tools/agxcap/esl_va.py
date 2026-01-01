#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Reference encoder of the G17 ESL absolute-VA immediate pair, and its cross-check against the real encoder.

Decoded 2026-11-18 (M3C-19) by running U:ESLStateLoadEncoderGen2::EslBuilder::loadAbsolute (in AGXMetalG17X) + finishRound in the unicorn
emulator (./scratch/agxmetal-g17x/emu) for every single VA bit and 300 random VAs; the loadAbsolute call emits two 8-byte LoadImmediate32 instructions and then
an 8-byte register load (RLD) through the pair. NOTES that settle the open points of M3C-18:

  * The first register-load pair of the store state block (4_00700c0e, same in all captures) is NOT a constant: it is the VA 0x100000e1ba0 = the buffer-pointer
    table slot in the user pool (pool 0x100000e0000 + 0x1ba0, qword 0 = out VA). Its low byte pair is "2c a0 / 3c 80": b1 = 0x80 | VA[6:0] = 0xa0 -> +0x20.
  * The second pair (cc a0 .. 00000c00 / dc 80 .. 4) is VA 0x10000018020 = the driver table at 0x18000 plus 0x20 (8 bytes read, zero). M3C-18's "out pointer pair"
    formula ((VA>>6)&0xffffff)<<8 only reproduced this by coincidence (0x30000 and 0x18000 give the same 0xc0000); the out buffer is reached through the slot.
  * Encoding per 32-bit half v (low half = VA[31:0], high half = VA[63:32]): b1 = 0x80 | v[6:0]; b3 = v[31:25] << 1; data = v[10:7] << 1 | v[12:11] << 10
    | v[24:13] << 16. Instruction bytes {op, b1, 0x02, b3} then data (le32). op = (register << 4) | 0xc.
  * Long form only when the low half has a bit >= 7 and the high half a bit >= 7 (VA bit >= 39). Smaller halves use a 2-byte short form (04 <v7> / 14 <v7>),
    which changes the block length; the C generator refuses those VAs. The RLD bytes (af 04 03 00 a8 0c 00 40 / cf 18 ..) depend only on registers and count.
  * The args-mode capture's pair 1 (cc b0 .. 00440002 / 4) decodes to VA 0x100000880b0.

  * M3C-20: the 8-byte register load (RLD) behind the pair is {dest << 4 | 0xf, pair_reg << 1, 3, 0, (count + 3) << 5 | 8, count == 1 ? 4 : 0xc, 0, 0x40}, count = 32-bit
    words loaded (a second buffer binding = count 4, `e8 0c 00 40`); the capture's loads are dest 10 / pair r2 (af 04 ..) and dest 12 / pair r12 (cf 18 ..).
    `--check-rld` compares counts 1..4 with the emulator (builder register counter 0: dest 0, pair 0).

Usage: esl_va.py VA [VA..]            print the 16-byte pair (op bytes 0c / 1c)
       esl_va.py --check-rld          compare the RLD for count 1..4 with the emulator
       esl_va.py --check [N]          compare N random VAs against the emulator (needs ./scratch/agxmetal-g17x/emu and its uv python)
"""
import random
import struct
import sys


def half(v):
    return 0x80 | (v & 0x7f), (v >> 24) & 0xfe, ((v >> 7) & 0xf) << 1 | ((v >> 11) & 3) << 10 | ((v >> 13) & 0xfff) << 16


def pair(va, op_lo=0x0c, op_hi=0x1c):
    if va >> 48 or not (va >> 7) & 0x1ffffff or not (va >> 39) & 0x1ff:
        raise ValueError('short form: not representable in the fixed-length block')
    l, h = half(va & 0xffffffff), half(va >> 32)
    return bytes([op_lo, l[0], 2, l[1]]) + struct.pack('<I', l[2]) + bytes([op_hi, h[0], 2, h[1]]) + struct.pack('<I', h[2])


def rld(dest, pair_reg, count):
    return bytes([dest << 4 | 0xf, pair_reg << 1, 3, 0, (count + 3) << 5 | 8, 4 if count == 1 else 0xc, 0, 0x40])


def emulated(va, count=2):
    sys.path.insert(0, './scratch/agxmetal-g17x/emu')
    from emu import Emu  # noqa: E402
    LA, FR = 0x252af493c, 0x252af2294
    e = Emu()
    mu, b, vec = e.mu, 0x20000000, 0x20003000
    mu.mem_map(b, 0x10000)
    mu.mem_write(b + 0x18, struct.pack('<Q', b + 0x20))
    mu.mem_write(b + 0x30, struct.pack('<Q', vec))
    e.call(LA, b, 4, count, va, 0, 0)
    for _ in range(3):
        e.call(FR, b, 1)
    s, en, _ = struct.unpack('<QQQ', e.r(vec, 24))
    return e.r(s, en - s)[:24]


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == '--check-rld':
        bad = 0
        for c in (1, 2, 3, 4):
            blk = emulated(0x100000e1ba0, c)  # pair at r0:r1 (counter 0): 16 bytes of pair, then the load
            want = rld(0, 0, c)
            got = blk[16:24]
            print('count', c, got.hex(' '), 'ok' if got == want else 'MISMATCH want ' + want.hex(' '))
            bad += got != want
        sys.exit(1 if bad else 0)
    if len(sys.argv) > 1 and sys.argv[1] == '--check':
        n = int(sys.argv[2]) if len(sys.argv) > 2 else 300
        random.seed(5)
        bad = 0
        for t in range(n):
            va = random.getrandbits(48)
            if t % 3 == 0:
                va = (1 << 40) | random.getrandbits(32)
            try:
                want = pair(va)
            except ValueError:
                continue
            got = emulated(va)[:16]
            if got != want:
                bad += 1
                print('MISMATCH %#x %s %s' % (va, got.hex(' '), want.hex(' ')))
        print('checked', n, 'bad', bad)
        sys.exit(1 if bad else 0)
    for a in sys.argv[1:]:
        print(a, pair(int(a, 0)).hex(' '))

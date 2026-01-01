# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The code record of a render program (USC heap record), as every captured one is laid out (s1-design.md 1.2; tools/agxgen/s1.py `code_record` is the generator's twin of this).

    +0x00  u16 record size, zeros to +0x40            (template layout of 63 of 65 captured fragment programs: frag/captures.py `split` checks it; the record writer computes the size)
    +0x40  64-byte preamble block: a program that ends with `end`, then 2-byte nops 0600   (TEMPLATE FROM CAPTURE: fragment programs without textures have `end` alone: code/691bc61bec028d0a +0x40)
    +0x80  the main program (the ESL ldshdr target), COMPILER OUTPUT: bytes from the black box assembler for the listing; ends with `end`, NO nop in front of it (s1-design.md F3)
    then zeros up to the next multiple of 0x40.
"""
import struct
from typing import List, Tuple

from tools.agx3c.frag import captures as CAP

END = CAP.END
NOP = CAP.NOP
GRAN = 0x40
PRE_OFF = CAP.PRE_OFF
MAIN_OFF = CAP.MAIN_OFF
PRE_TEMPLATE_CAPTURE = 'code/691bc61bec028d0a'


def preamble_template() -> bytes:
    """the preamble program of the captured fs_min (`end`)"""
    p = CAP.snapshot()['programs'][PRE_TEMPLATE_CAPTURE]
    return bytes.fromhex(p['pre'])


def code_record(main: bytes, pre: bytes = None) -> bytes:
    pre = preamble_template() if pre is None else pre
    if len(pre) > 0x40 or pre[-4:] != END or len(pre) % 2:
        raise ValueError('preamble must end with end and fit 64 bytes')
    if main[-4:] != END or len(main) % 2:
        raise ValueError('main program must end with end')
    size = (MAIN_OFF + len(main) + GRAN - 1) // GRAN * GRAN
    rec = bytearray(size)
    struct.pack_into('<H', rec, 0, size)
    rec[PRE_OFF:PRE_OFF + len(pre)] = pre
    for o in range(PRE_OFF + len(pre), MAIN_OFF, 2):
        rec[o:o + 2] = NOP
    rec[MAIN_OFF:MAIN_OFF + len(main)] = main
    return bytes(rec)


def ranges(main_len: int, pre_len: int, size: int) -> List[dict]:
    """which bytes are compiler output and which come from a capture template, as ranges of the record"""
    r = [
        {'from': 0x00, 'to': 0x02, 'what': 'u16 record size', 'origin': 'record writer (computed from the program length: (0x80 + program + 0x3f) & ~0x3f)'},
        {'from': 0x02, 'to': PRE_OFF, 'what': 'zeros', 'origin': 'template: layout of the captured records (header words are 0)'},
        {'from': PRE_OFF, 'to': PRE_OFF + pre_len, 'what': 'preamble program (end)', 'origin': 'template from capture %s +0x40 (fragment programs without textures)' % PRE_TEMPLATE_CAPTURE},
        {'from': PRE_OFF + pre_len, 'to': MAIN_OFF, 'what': 'nops 0600', 'origin': 'template from capture (same block)'},
        {'from': MAIN_OFF, 'to': MAIN_OFF + main_len, 'what': 'main program', 'origin': 'COMPILER OUTPUT: black-box bytes of the listing'},
    ]
    if MAIN_OFF + main_len < size:
        r.append({'from': MAIN_OFF + main_len, 'to': size, 'what': 'zero padding to a multiple of 0x40', 'origin': 'record writer'})
    return r


def split(rec: bytes) -> Tuple[bytes, bytes]:
    return CAP.split(rec)

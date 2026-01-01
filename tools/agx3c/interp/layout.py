# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Operand roles of the subset instructions (the `opNNNNN dst, flags, src, mod, ...` shapes of ISA reference section 7; docs/SUBSET.md prints this table).

Pattern letters, one per operand:
  d  destination register (the next operand is its flags immediate, written `#`)
  s  source register or uniform window; the NEXT operand is its modifier immediate (bit 4 = last use)
  S  store data register: its last-use bit is bit 4 of the NEXT operand (the flags word)
  B  64-bit base (uniform window or register pair); its modifier immediate follows and is ignored
  F  flag operand (FLAGn, FLAGTRUE, FLAGFALSE) read
  f  flag operand written
  #  immediate (flags, modifiers, constants, ctrl words)
  r  special register name
`s` and `S` registers are read; a register that is both read and written by one instruction is an overwrite (reads the old value, which ends)."""

LAYOUT = {
    12715: 'd##', 574: 'd#', 575: 'd#', 14980: 'd#r#', 14981: 'd#r#',
    615: '###s#', 14982: 'd####',
    606: 'd#s#', 610: 'd#s#',
    11082: 'd#s#s#', 11079: 'd##s#', 12592: 'd#s#s#', 12591: 'd#s##', 11754: 'd#s##s#', 11756: 'd#s#s##', 11757: 'd#s#s#s#', 11758: 'd#s#s#s#', 11084: 'd#s##',
    443: 'd#s#s#', 14496: 'd#s#s#', 17880: 'd#s#s#', 15312: 'd##s#s##', 17166: 'd##s#s##', 16959: 'd#s#s#', 15311: 'd##s###', 16957: 'd#s##', 17165: 'd##s###',
    1020: 'd#s#s#', 3312: 'd#s#s#', 2212: 'd#s#s#s#', 3680: 'd#s#', 3872: 'd#s#', 1294: 'd#s#', 2592: 'd#s#', 3320: 'd##s#',
    1028: 'd##s#', 2214: 'd#s#s##', 2220: 'd#s##s#', 2222: 'd#s###', 442: 'd#s##', 14495: 'd#s##', 17879: 'd#s##', 12589: 'd##s#',   # section 15 immediate forms
    12104: 'd###s#', 10225: 'd###s#',
    12297: 'd##s#s###', 12290: 'd##s##s#s#', 10605: 'd##s#s#s#s#',
    11169: 'f##s##', 11170: 'f##s#s#', 11172: 'f##s##', 5659: 'f##s#s#',
    602: '#F#', 603: '#F#', 597: '##', 595: '#F#', 599: '#F#', 593: '#F#', 598: '#F#', 478: '##', 482: '##', 706: '#', 14404: '#', 466: '###',
    17026: 'd#s#', 17066: 'd#s#', 17058: 'd#s#', 16982: 'd#s#', 17034: 'd#s#', 17074: 'd#s#', 17050: 'd#s#', 17042: 'd#s#',
    13237: 'd##B#s###', 13249: 'd##B#s###', 13261: 'd##B#s###', 13273: 'd##B#s###', 14209: 'S##B#s###', 13231: 'd###s###', 14203: 'S###s###', 10914: '##B#s###s#', 10918: '##B####s#', 12636: '##B#s###s#', 12668: 'd##B#s###s#',
    # memory: data, flags, ctrl, base (+ its modifier), index (+ modifier), offset, size
    13555: 'd##B#s###', 13519: 'd##B#s###', 13564: 'd##B#s###', 13582: 'd##B#s###', 13573: 'd##B#s###',
    17333: 'S##B#s###', 17297: 'S##B#s###', 17342: 'S##B#s###', 17360: 'S##B#s###', 17351: 'S##B#s###',
}


def roles(op, ops):
    """-> pattern string for this operand list (memory forms without an index register have one operand less); None if the opcode has no layout"""
    p = LAYOUT.get(op)
    if p is None:
        return None
    if op in (13555, 13519, 13564, 13582, 13573, 17333, 17297, 17342, 17360, 17351) and len(ops) == 8:
        p = p[:5] + '###'                       # no index register: base, mod, #, #off, #size
    return p

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Instruction objects: an MC opcode id plus the operand list in the text form of the ISA reference (`opNNNNN dst, flags, src, mod, ...`).

An operand is (kind, num):
  ('#', value)          immediate (the flag / modifier words, ctrl words, constants, displacements)
  ('R', n) ('RL', n) ('RH', n)   general register n, its low or high 16-bit half
  ('Rx2', n) ('Rx3', n) ('Rx4', n)   register pair / triple / quad R(n)_R(n+1)...
  ('U/w', n)            uniform window starting at byte offset... as printed by the reference: `U<n>/<w>` (n = first 16-bit uniform half, w = bytes)
  ('FLAG', n)           FLAG0..FLAG14; ('FLAGTRUE', 0) ('FLAGFALSE', 0)
  ('SR_NAME', 0)        special register by name
"""
import re
from . import names

M64 = (1 << 64) - 1


def fmt_operand(o):
    kind, num = o
    if kind == '#':
        return '#%#x' % (num & M64 if num < 0 else num)
    if kind in ('R', 'RL', 'RH'):
        return 'R%d%s' % (num, kind[1:])
    if kind.startswith('Rx'):
        return '_'.join('R%d' % (num + i) for i in range(int(kind[2:])))
    if kind.startswith('U/'):
        return 'U%d/%s' % (num, kind[2:])
    if kind == 'FLAG':
        return 'FLAG%d' % num
    return kind


def parse_operand(t):
    t = t.strip()
    if t.startswith('#'):
        v = int(t[1:], 0)
        return ('#', v)
    m = re.fullmatch(r'R(\d+)([LH]?)', t)
    if m:
        return ('R' + m.group(2), int(m.group(1)))
    m = re.fullmatch(r'R(\d+)((?:_R\d+)+)', t)
    if m:
        return ('Rx%d' % (1 + len(m.group(2).split('_')) - 1), int(m.group(1)))
    m = re.fullmatch(r'U(\d+)/(\d+)', t)
    if m:
        return ('U/' + m.group(2), int(m.group(1)))
    m = re.fullmatch(r'FLAG(\d+)', t)
    if m:
        return ('FLAG', int(m.group(1)))
    return (t, 0)


class Insn(object):
    def __init__(self, op, operands, length=0, offset=0, raw=b'', exemplar_only=False):
        self.exemplar_only = exemplar_only
        self.op = op
        self.ops = [tuple(o) for o in operands]
        self.length = length
        self.offset = offset
        self.raw = raw

    def text(self):
        return 'op%d %s' % (self.op, ', '.join(fmt_operand(o) for o in self.ops))

    def __repr__(self):
        return '<%s @%d %s>' % (names.NAMES.get(self.op, '?'), self.offset, self.text())

    def imm(self, i):
        k, v = self.ops[i]
        assert k == '#', (self, i)
        return v


def parse_text(line, offset=0):
    """`op11079 R0, #0x0, #3, R0, #0x10` -> Insn (length 0: not encoded)"""
    m = re.match(r'op(\d+)\s*(.*)$', line.strip())
    if not m:
        raise ValueError('not an opNNNNN line: %r' % line)
    rest = m.group(2).strip()
    ops = [parse_operand(t) for t in rest.split(',')] if rest else []
    return Insn(int(m.group(1)), ops, 0, offset)

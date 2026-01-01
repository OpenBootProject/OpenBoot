# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Text front-end: kernel text lines -> Insn lists the interpreter runs directly (what a compiler back end would emit).

Accepted lines: `opNNNNN op, op, ...` (the text of the ISA reference), the assembler's friendly forms of tools/agx3asm (rld rN, sr23 / lddev.14 rD, [uB + rI] / stdev.10 [uB + rI], rS /
ldimm rN, v / nop / end), labels `NAME:` and `@NAME` as the displacement operand of the jumps 478 / 482 (a label resolves to the displacement in INSTRUCTION INDEX units: a text program
has no byte layout, every instruction has length 1 and offset = its index). `;` starts a comment.
"""
import re
from .insn import Insn, parse_operand

M64 = (1 << 64) - 1


def parse_slot(t):
    k, v = parse_operand(t)
    return k, v


def friendly(ln):
    """the assembler's friendly lines of the kernel texts -> Insn with the flag / modifier words of the captured kernels (those bytes are fixed: the assembler never changes
    them) or None. Unknown words are None."""
    m = re.fullmatch(r'rld r(\d+), sr23', ln)
    if m:
        return Insn(14980, [('R', int(m.group(1))), ('#', 0x100000), ('SR_TP_IN_GRID_X', 0), ('#', 0)])
    m = re.fullmatch(r'lddev\.14 r(\d+), \[u(\d+) \+ r(\d+)\]', ln)
    if m:
        return Insn(13555, [('R', int(m.group(1))), ('#', 0x2001800000), ('#', 0x20000812), ('U/8', int(m.group(2))), ('#', 0), ('R', int(m.group(3))), ('#', 0), ('#', 0), ('#', 4)])
    m = re.fullmatch(r'stdev\.10 \[u(\d+) \+ r(\d+)\], r(\d+)', ln)
    if m:
        return Insn(17333, [('R', int(m.group(3))), ('#', 0x80000010), ('#', 0x20000812), ('U/8', int(m.group(1))), ('#', 0), ('R', int(m.group(2))), ('#', 0x10), ('#', 0), ('#', 4)])
    m = re.fullmatch(r'ldimm r(\d+), (0x[0-9a-fA-F]+|\d+)', ln)
    if m:
        return Insn(12715, [('R', int(m.group(1))), ('#', 0), ('#', int(m.group(2), 0))])
    m = re.fullmatch(r'iadd32 r(\d+), r(\d+), r(\d+)', ln)          # the ESL form: rd = ra + 16 * rb (modifier #0x400 = shift field 4; flags unknown, taken 0)
    if m:
        return Insn(11082, [('R', int(m.group(1))), ('#', 0), ('R', int(m.group(2))), ('#', 0), ('R', int(m.group(3))), ('#', 0x400)], exemplar_only=True)
    m = re.fullmatch(r'iadd32 r(\d+), r(\d+), r(\d+), lsl 0', ln)
    if m:
        return Insn(11082, [('R', int(m.group(1))), ('#', 0), ('R', int(m.group(2))), ('#', 0), ('R', int(m.group(3))), ('#', 0)], exemplar_only=True)
    m = re.fullmatch(r'imadd32 r(\d+), r(\d+), r(\d+), r(\d+)l', ln)
    if m:
        return Insn(11758, [('R', int(m.group(1))), ('#', 0), ('R', int(m.group(2))), ('#', 0), ('R', int(m.group(3))), ('#', 0), ('RL', int(m.group(4))), ('#', 0)], exemplar_only=True)
    if ln in ('nop', 'end'):
        return Insn(14404 if ln == 'nop' else 706, [('#', 0)])
    return None


def text_program(ls):
    """kernel text lines -> (list of (Insn or None for unparsable / outside the subset, source line), labels, jump targets). Labels are kept; `@L` operands become ('#', None) and
    the jump's target index is recorded."""
    prog, labels, jumps = [], {}, {}
    for ln in ls:
        if ln.endswith(':'):
            labels[ln[:-1]] = len(prog)
            continue
        ins = friendly(ln)
        if ins is None:
            mn = ln.split()[0].rstrip(',')
            if re.fullmatch(r'op\d+', mn):
                rest = ln.split(None, 1)[1] if ' ' in ln else ''
                ops = []
                for t in rest.split(','):
                    t = t.strip()
                    if t.startswith('@'):
                        jumps[len(prog)] = t[1:]
                        ops.append(('#', None))
                    else:
                        k, v = parse_slot(t)
                        ops.append((k, v))
                ins = Insn(int(mn[2:]), ops)
        prog.append((ins, ln))
    return prog, labels, jumps



def load(lines, strict_labels=True):
    """-> [Insn] with offset = index and length 1"""
    if isinstance(lines, str):
        lines = lines.splitlines()
    ls = [l.split(';')[0].strip() for l in lines]
    ls = [l for l in ls if l]
    prog, labels, jumps = text_program(ls)
    out = []
    for i, (ins, ln) in enumerate(prog):
        if ins is None:
            raise ValueError('cannot parse %r' % ln)
        ops = list(ins.ops)
        if i in jumps:
            ops[1] = ('#', (labels[jumps[i]] - i) & M64)
        o = Insn(ins.op, ops, 1, i)
        out.append(o)
    return out

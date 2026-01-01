# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Last-use analysis on instruction lists: which source reads end a value (modifier bit 4 = #0x10) and a static lint for reads after a last-use read.

Rule (ISA reference section 2): the last read of a value carries #0x10 and the register reads 0 afterwards; a register read again keeps #0x20 (or #0x00). The destination overwrite
of the same instruction ends the old value (`rd = rd + x` reads rd with #0x10). Registers are tracked as 16-bit halves (R5 = halves 10, 11; R5L = 10; R5H = 11).
The control-flow graph follows the jumps (`b` 478 and `bn` 482 fall through AND jump); mask scopes are ignored (a read in the other arm of an if / else is reported: the
reference notes the same false alarm for cf_ret / cf_br_f_lt, hardware fact)."""
from .layout import roles


def halves(kind, num):
    if kind == 'R':
        return {2 * num, 2 * num + 1}
    if kind == 'RL':
        return {2 * num}
    if kind == 'RH':
        return {2 * num + 1}
    if kind.startswith('Rx'):
        return {h for i in range(int(kind[2:])) for h in (2 * (num + i), 2 * (num + i) + 1)}
    return set()


def reads_writes(ins):
    """-> (reads, writes): reads = [(operand index of the modifier-carrying slot, halves, modifier index)], writes = set of halves.
    A read's modifier lives in operand modifier index `mi` (for a store's data register: the flags operand, index 1)"""
    p = roles(ins.op, ins.ops)
    if p is None:
        raise KeyError('no operand layout for op%d' % ins.op)
    rd, wr = [], set()
    for i, c in enumerate(p):
        if i >= len(ins.ops):
            break
        k, n = ins.ops[i]
        if c == 'd':
            wr |= halves(k, n)
        elif c == 's' and k in ('R', 'RL', 'RH') or c == 's' and k.startswith('Rx'):
            rd.append((i, halves(k, n), i + 1))
        elif c == 'S':
            rd.append((i, halves(k, n), 1))
        elif c == 'B' and k.startswith('Rx'):
            rd.append((i, halves(k, n), i + 1))
    return rd, wr


def mod_of(ins, mi):
    k, v = ins.ops[mi]
    return v if k == '#' and v is not None else 0


def successors(prog, target):
    """prog: list of Insn; target(i) -> index of the jump target or None. Returns list of successor lists"""
    n = len(prog)
    out = []
    for i, ins in enumerate(prog):
        s = []
        if ins.op == 706:
            pass
        else:
            if i + 1 < n:
                s.append(i + 1)
            if ins.op in (478, 482):
                t = target(i)
                if t is not None:
                    s.append(t)
        out.append(s)
    return out


def jump_target_by_offset(prog):
    by = {ins.offset: i for i, ins in enumerate(prog)}

    def t(i):
        ins = prog[i]
        d = ins.ops[1][1]
        d = d - (1 << 64) if d >> 63 else d
        return by.get(ins.offset + d)
    return t


def liveness(prog, succ):
    """halves live after each instruction (live-out) by iterating to a fixed point"""
    rw = [reads_writes(i) for i in prog]
    live_in = [set() for _ in prog]
    live_out = [set() for _ in prog]
    changed = True
    while changed:
        changed = False
        for i in range(len(prog) - 1, -1, -1):
            lo = set()
            for s in succ[i]:
                lo |= live_in[s]
            rd, wr = rw[i]
            li = (lo - wr)
            for _, h, _m in rd:
                li |= h
            if lo != live_out[i] or li != live_in[i]:
                live_out[i], live_in[i] = lo, li
                changed = True
    return rw, live_out


def is_last(rw_i, live_out_i, halves_read):
    rd_, wr = rw_i
    return all(h in wr or h not in live_out_i for h in halves_read)


def lint(prog, target=None):
    """-> [(pc of the dropping read, halves, pc of a later read)]: reads of a register that an earlier read dropped (modifier bit 4), on any path before it is rewritten"""
    target = target or jump_target_by_offset(prog)
    succ = successors(prog, target)
    rw = [reads_writes(i) for i in prog]
    viol = []
    for i, ins in enumerate(prog):
        for oi, hs, mi in rw[i][0]:
            if mod_of(ins, mi) & 0x10:
                start = frozenset(set(hs) - rw[i][1])
                seen = set()
                work = [(j, start) for j in succ[i]] if start else []
                while work:
                    j, dropped = work.pop()
                    if (j, dropped) in seen:
                        continue
                    seen.add((j, dropped))
                    rd, wr = rw[j]
                    for _, h2, _m in rd:
                        hit = dropped & h2
                        if hit:
                            viol.append((ins.offset, sorted(hit), prog[j].offset))
                    nd = frozenset(dropped - wr)
                    if nd:
                        work += [(k2, nd) for k2 in succ[j]]
    out, seen = [], set()
    for v in viol:
        key = (v[0], tuple(v[1]), v[2])
        if key not in seen:
            seen.add(key)
            out.append(v)
    return out


def renormalise(prog, target):
    """the text of the kernel generators marks every register read #0x10; lint_lastuse.fix_lines then keeps #0x20 on every read that is followed by another read of the value. Same
    rule here: returns a list of (instruction index, modifier operand index, new modifier) for the reads whose #0x10 must become #0x20."""
    succ = successors(prog, target)
    rw, lo = liveness(prog, succ)
    fixes = []
    for i, ins in enumerate(prog):
        for oi, hs, mi in rw[i][0]:
            m = mod_of(ins, mi)
            if m & 0x10 and not is_last(rw[i], lo[i], hs):
                fixes.append((i, mi, (m & ~0x10) | 0x20))
    return fixes

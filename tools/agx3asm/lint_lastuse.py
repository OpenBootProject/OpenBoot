#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""lint_lastuse: the last-use rule on ASSEMBLED shader bytes (hardware-proven 2026-11-19, lastuse-hw-report.md): a register source with modifier #0x10 is dropped by the read, the register
reads 0 afterwards. A kernel that reads such a register again before redefining it computes with 0 (or, if the value was 0 anyway, passes by luck).

Works on bytes (Apple's MC decoder, agx3mc.py), so it covers every text form the generators use (friendly lddev / stdev, opNNNNN lines, .byte). Roles come from the MCInstrDesc: the first
num_defs operands are destinations, every other register operand is a source, a source register is followed by its modifier immediate. Registers are tracked in 16-bit halves
(R5 = both halves, R5L / R5H one; register tuples R0_R1_R2_R3 = their registers, both halves). Flow: the control-flow graph of the code (op478 back edge, op482 jump forward: both can fall through);
a redefinition on the way kills the register; a read on ANY path after the #0x10 read is a violation (if / else arms are both followed, so a read in the other arm is a known false
positive: put such a case on the allow-list explicitly).

  lint(code) -> [(byte offset of the dropping read, register name, byte offset of the later read)]
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

LAST_USE = 0x10
# Hardware-proven PASS kernels whose later read of the index register lies in a lane-masked arm that no lane can enter after the first store (op595 return scopes: the lanes that stored in an
# arm are disabled in the next arms). The lint follows both arms and flags them; they stay as generated (3 / 1 PASS on hardware) and sit on the test's allow-list.
MASKED_PATHS = {'cf_ret', 'cf_br_f_lt'}
_REGN = re.compile(r'^R(\d+)([LH]?)$')
_mc = None


def mc():
    global _mc
    if _mc is None:
        import agx3asm as A
        _mc = A._mc().mc
    return _mc


def halves(name):
    """MC register name -> set of 16-bit halves (2n, 2n+1); non-general registers (FLAG0, SR_*, uniform) -> empty"""
    h = set()
    for part in name.split('_'):
        m = _REGN.match(part)
        if not m:
            return set() if not h else h
        n = int(m.group(1))
        h |= {2 * n} if m.group(2) == 'L' else {2 * n + 1} if m.group(2) == 'H' else {2 * n, 2 * n + 1}
    return h


def decode(code):
    """-> [dict(off, size, op, defs, srcs=[(halves, name, modifier or None)], target)] ; raises ValueError on bytes the MC layer cannot decode"""
    m = mc()
    out, o = [], 0
    while o < len(code):
        i = m.decode(code[o:o + 32])
        if not i.size:
            raise ValueError('cannot decode at %d' % o)
        nd = m.desc(i.opcode)['num_defs']
        ops = [(k, m.reg_name(v) if k == 1 else v) for k, v in i.ops]
        defs, srcs = set(), []
        k = 0
        while k < len(ops):
            kind, v = ops[k]
            if kind == 1 and halves(v):
                mod = ops[k + 1][1] if k + 1 < len(ops) and ops[k + 1][0] == 2 else None
                if nd and not defs and k == 0:
                    defs |= halves(v)
                elif nd and k == 0:
                    pass
                else:
                    srcs.append((halves(v), v, mod))
            k += 1
        target = None
        if i.opcode in (478, 482):
            imm = ops[-1][1]
            imm = imm - (1 << 64) if imm >> 63 else imm
            target = o + imm
        out.append(dict(off=o, size=i.size, op=i.opcode, defs=defs, srcs=srcs, target=target))
        o += i.size
    return out


def lint(code):
    ins = decode(code)
    at = {x['off']: n for n, x in enumerate(ins)}
    bad = []
    for n, x in enumerate(ins):
        for hs, name, mod in x['srcs']:
            if mod != LAST_USE:
                continue
            live = set(hs) - x['defs']  # a source the instruction itself redefines is dead afterwards
            if not live:
                continue
            seen, stack, hit = set(), [(n + 1, frozenset(live))], None
            while stack and hit is None:
                j, lv = stack.pop()
                if j >= len(ins) or (j, lv) in seen or not lv:
                    continue
                seen.add((j, lv))
                y = ins[j]
                used = set().union(*[s[0] for s in y['srcs']]) if y['srcs'] else set()
                if lv & used:
                    hit = (y['off'], sorted(lv & used)[0])
                    break
                lv = lv - y['defs']
                nxt = [j + 1]
                if y['target'] is not None and y['target'] in at:
                    nxt.append(at[y['target']])
                if y['op'] == 706:
                    nxt = []
                for t in nxt:
                    stack.append((t, frozenset(lv)))
            if hit:
                bad.append((x['off'], 'R%d%s' % (hit[1] // 2, 'H' if hit[1] & 1 else 'L') if name[-1] in 'LH' else 'R%d' % (hit[1] // 2), hit[0]))
    return bad


_STDEV10 = re.compile(r'^stdev\.10 \[u(\d+) \+ r(\d+)\], r(\d+)$')


def _explicit_stdev(ln):
    m = _STDEV10.match(ln.strip())
    if not m:
        return None
    u, i, d = (int(x) for x in m.groups())
    new = 'op17333 R%d, #0x80000010, #0x20000812, U%d/8, #0x0, R%d, #0x10, #0x0, #0x4' % (d, u, i)
    import agx3asm as A
    assert A.assemble(new) == A.assemble(ln), (ln, new)  # same bytes as the friendly form: only the modifier can change now
    return new


def fix_lines(lines, resolve=lambda ls: [x for x in ls if not x.endswith(':')], max_iter=40):
    """the generators' habit was #0x10 on every operand. Demote it: every `Rn, #0x10` source that the lint finds read again later becomes `Rn, #0x20` (kept), until the code is clean. The
    last read of a register keeps its #0x10. `lines` may contain labels and `@L` jump targets: `resolve(lines)` -> text without labels (gen_ktab.cf_text), one text line per instruction,
    in the order of the non-label lines. Friendly forms with fixed flags (lddev.14, stdev.10) cannot be changed and are never flagged."""
    import agx3asm as A
    lines = list(lines)
    stuck = set()  # violations at fixed-flag friendly forms (stdev.10): cannot be changed, stay for the allow-list
    for _ in range(max_iter):
        res = resolve(lines)
        offs, o = [], 0
        for ln in res:
            offs.append(o)
            o += len(A.assemble(ln))
        bad = [b for b in lint(A.assemble('\n'.join(res) + '\n')) if (b[0], b[1]) not in stuck]
        if not bad:
            return lines
        body = [i for i, x in enumerate(lines) if not x.endswith(':')]
        assert len(body) == len(res), 'resolve() must keep one line per non-label line'
        for off, reg, _ in bad:
            k = max(i for i, x in enumerate(offs) if x <= off)
            n = int(re.match(r'R(\d+)', reg).group(1))
            new = re.sub(r'\bR%d([LH]?), #0x10\b' % n, r'R%d\1, #0x20' % n, lines[body[k]])
            if new == lines[body[k]]:
                new = _explicit_stdev(lines[body[k]])  # friendly `stdev.10 [uB + rI], rD` = op17333 with data flags 0x80000010 (wait + last use) and index modifier 0x10
                if new is None:
                    stuck.add((off, reg))
                else:
                    new = re.sub(r'\bR%d([LH]?), #0x10\b' % n, r'R%d\1, #0x20' % n, new)
            lines[body[k]] = new
    raise AssertionError('last-use fix does not converge')


if __name__ == '__main__':
    import gen_ktab as G
    import agx3asm as A
    src = G.sources()
    for e in G.table():
        b = lint(A.assemble(src[e['name']]))
        if b:
            print(e['name'], b)

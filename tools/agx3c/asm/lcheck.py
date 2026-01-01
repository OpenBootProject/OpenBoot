# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Independent listing-level checker (fix pass 1, finding C).

Works on a FINAL listing (physical registers, as the hand-over files and the black box see it), written from the hardware rules in docs/BACKEND.md and the review, NOT from the
generator (be/agx3_waits.c, be/agx3_lastuse.c share no code or bookkeeping with it): registers are tracked as 16-bit halves, a tuple operand (R4_R5_R6_R7, R2_R3) covers every register of
the tuple, producers are recognised from the token field of their own flags word (bits 20..23), consumers from the wait bits 24..31.

Rules (each yields one `Finding(rule, index, message)`):
  wait-read     an instruction reads a register of a still pending load result without the wait bit of that token                           (review b01)
  wait-overwrite an instruction overwrites a register of a still pending load result before that token was waited                          (b04)
  token-dup     two pending producers hold the same rld token 1..7 (only token 8 is a batch), or a token outside 1..8                       (b05)
  token-never   a wait bit for a token with nothing pending                                                                                 (b10)
  bit37         bit 37 must be on the LAST token-8 producer of a waited batch and on no other (stack reloads 14982 never carry it)       (b05, b08)
  pending-cf    something is still pending at a pop / break / jump / end of scope or at a push that does not wait for it                    (b07)
  read-dropped  a register read after a read that carried the last-use bit and with no write in between (all paths, tuple-aware)           (b02, b06)
  kept-overwritten a register is overwritten right after a read that did NOT carry the last-use bit (the value was promised to be read again)  (--test-bad-ra: two live values in one register)
  jump-scope    a jump (478 / 482) whose target is not in the same mask scope instance as the jump                                        (b03)
  cc            a flag compare (11169 / 11170 / 12297 / 12290 / 10605) with a condition code no passed kernel has                         (b09)
  frame / slot  stack ops: odd slot, word 0 / 4..7, slot beyond the frame, a slot written again before its previous value was reloaded    (--test-bad-frame / --test-bad-spill)

`load_index_promises` (CLI: --old-index-policy) switches the `kept-overwritten` rule ON. It is valid only for listings made with the OLD last-use policy (`--precedent=off`: a read without the
drop bit promises another read, the index of a device load is dropped at its last use): then a clobbered register is found (the --test-bad-ra hook). With the default compiler policy
(--precedent=strict) the index of a device load is never dropped, an undropped read promises nothing, and a clobbered value and a dead one look alike at listing level: the rule is not run,
the C allocation validator and the strict interpreter catch the bad allocation (test_the_bad_ra_hook_under_the_strict_policy...).

Scope model for the dataflow rules: at the pop of an if scope (op602 ... op597) the drop / promise state is the INTERSECTION of the state at its push and the state at its pop (the arm's lanes
and the other lanes are different lanes: a drop made inside an arm is not assumed for a read after the pop, and a register written inside an arm counts as defined; both are FALSE NEGATIVES
accepted to avoid false alarms in the sibling arm of an if / else and after an if / else whose arms both write); a loop scope keeps its state and the back edge of op478 joins into the state at its
label. `kept-overwritten` is not checked inside a loop scope (loop-carried values are pinned: read without the drop bit all through the loop and overwritten at the latch).

    python3 -m tools.agx3c.asm.lcheck FILE.agx3s ...        # prints findings, exit 1 when any
"""
import os
import re
import sys
from typing import Dict, List, NamedTuple, Optional, Set, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.interp import layout as L  # noqa: E402
from tools.agx3c.interp.insn import parse_operand  # noqa: E402

LOADS_TOKEN8 = 8
CC_POS = {11169: 2, 11170: 2, 12297: 2, 12290: 2, 10605: 2}
CF_NOWAIT = {597, 598, 599, 603, 478, 482, 595}
PUSH = {602}
POP = {597}
JUMPS = {478, 482}
STORE_SPILL = 615      # its flags word 0x80700000 is a constant of the form (it carries the token-8 wait bit always; bits 20..22 are not a token)
RELOAD = 14982
LOAD_IDS = {13555, 13519, 13564, 13582, 13573}      # device loads (token-8 producers with an index operand)


class Finding(NamedTuple):
    rule: str
    index: int
    message: str

    def __str__(self):
        return '%s at instruction %d: %s' % (self.rule, self.index, self.message)


class I:
    __slots__ = ('op', 'ops', 'text', 'label_ops', 'line', 'web')

    def __init__(self, op, ops, text, label_ops, line):
        self.op, self.ops, self.text, self.label_ops, self.line = op, ops, text, label_ops, line
        self.web = None


def parse(text: str):
    """-> (instructions, {label: index of the instruction it precedes}, frame words or None)"""
    prog, labels, frame = [], {}, None
    for n, raw in enumerate(text.splitlines(), 1):
        m = re.search(r'frame_words=(\d+)', raw)
        if m and raw.lstrip().startswith(';'):
            frame = int(m.group(1))
        body = raw.split(';')[0].strip()
        if not body:
            continue
        m = re.match(r'^frame\s+(\d+)$', body)
        if m:
            frame = int(m.group(1))
            continue
        m = re.match(r'^([A-Za-z_.$][\w.$]*):$', body)
        if m:
            labels[m.group(1)] = len(prog)
            continue
        m = re.match(r'^op(\d+)\s*(.*)$', body)
        if not m:
            raise ValueError('line %d: cannot parse %r' % (n, body))
        toks = [t.strip() for t in m.group(2).split(',')] if m.group(2).strip() else []
        lab, ops = None, []
        for t in toks:
            if t.startswith('@'):
                lab = t[1:]
                ops.append(('#', None))
            else:
                ops.append(parse_operand(t))
        ins = I(int(m.group(1)), ops, body, lab, n)
        mw = re.search(r';\s*web (\d+)', raw)
        ins.web = int(mw.group(1)) if mw else None
        prog.append(ins)
    return prog, labels, frame


def halves(kind: str, num: int) -> Set[int]:
    if kind == 'R':
        return {2 * num, 2 * num + 1}
    if kind == 'RL':
        return {2 * num}
    if kind == 'RH':
        return {2 * num + 1}
    if kind.startswith('Rx'):
        return {h for i in range(int(kind[2:])) for h in (2 * (num + i), 2 * (num + i) + 1)}
    return set()


def pattern(i: I) -> Optional[str]:
    return L.roles(i.op, i.ops)


def flags_index(i: I) -> int:
    p = pattern(i)
    if p is None or not i.ops:
        return 0
    if i.op == STORE_SPILL:
        return 2                       # op615 #slot, #0, <flags word>, Rsrc, #mod
    if p[0] in 'dS' or p[0] == 'f':
        return 1
    return 0


def flags_word(i: I) -> int:
    fi = flags_index(i)
    if fi < len(i.ops) and i.ops[fi][0] == '#' and i.ops[fi][1] is not None:
        return i.ops[fi][1]
    return 0


def reads_writes(i: I):
    """-> (reads [(halves, drop?)], writes [halves]); the drop bit of a source is bit 4 of the immediate that follows it (a store's data register: the flags word)"""
    p = pattern(i)
    rd, wr = [], []
    if p is None:
        return rd, wr
    for k, c in enumerate(p):
        if k >= len(i.ops):
            break
        kind, num = i.ops[k]
        if c == 'd':
            wr.append(halves(kind, num))
        elif c in 'sB' and (kind in ('R', 'RL', 'RH') or kind.startswith('Rx')):
            mi = k + 1
            v = i.ops[mi][1] if mi < len(i.ops) and i.ops[mi][0] == '#' and i.ops[mi][1] is not None else 0
            # the index of an asynchronous device load is never dropped by the compiler (--precedent=strict) and promises nothing: marked by a third element
            rd.append((halves(kind, num), bool(v & 0x10), i.op in LOAD_IDS and c == 's' and 'B' in p[:k]))
        elif c == 'S':
            v = i.ops[1][1] if len(i.ops) > 1 and i.ops[1][0] == '#' and i.ops[1][1] else 0
            rd.append((halves(kind, num), bool(v & 0x10), False))
    return rd, wr


def scopes(prog: List[I]):
    """-> (stack_before: list of tuple of push indices per instruction, kind of each push 'loop' | 'if', matching pop index per push, stack at the end)"""
    stack, before, kind, pop_of = [], [], {}, {}
    for idx, i in enumerate(prog):
        before.append(tuple(stack))
        if i.op in PUSH:
            kind[idx] = 'loop' if any(o[0] == 'FLAGTRUE' for o in i.ops) else 'if'
            stack.append(idx)
        elif i.op in POP:
            if stack:
                pop_of[stack.pop()] = idx
    return before, kind, pop_of, tuple(stack)


def cc_sets() -> Dict[int, Set[int]]:
    """the condition codes seen in passed kernels, from the precedent database"""
    from tools.agx3c.asm import precedent as P
    db = P.load_db()
    out = {}
    for key, f in db['forms'].items():
        op = int(key.split('|')[0])
        if op in CC_POS:
            for Lx in f.values():
                s = Lx['pos'].get(str(CC_POS[op]))
                if s:
                    out.setdefault(op, set()).update(int(v, 16) for v in s['vals'])
    return out


def check(text: str, cc_ok: Optional[Dict[int, Set[int]]] = None, load_index_promises: bool = False) -> List[Finding]:
    prog, labels, frame = parse(text)
    F: List[Finding] = []
    cc_ok = cc_ok if cc_ok is not None else cc_sets()
    from tools.agx3c.asm import precedent as P
    hw_waits = {int(k): set(v['bits']) for k, v in P.load_db()['waits'].items()}
    before, kind, pop_of, end_stack = scopes(prog)
    if end_stack:
        F.append(Finding('jump-scope', len(prog), 'a push is never popped'))

    # --- jump scope
    for idx, i in enumerate(prog):
        if i.op in JUMPS and i.label_ops:
            if i.label_ops not in labels:
                F.append(Finding('jump-scope', idx, 'undefined label %s' % i.label_ops))
                continue
            t = labels[i.label_ops]
            ts = before[t] if t < len(prog) else end_stack
            if ts != before[idx]:
                F.append(Finding('jump-scope', idx, 'op%d to %s (instruction %d) leaves or enters a mask scope: scope stack at the jump %s, at the target %s' % (i.op, i.label_ops, t, list(before[idx]), list(ts))))
            if i.op == 482 and t <= idx:
                F.append(Finding('jump-scope', idx, 'op482 jumps backwards'))

    # --- condition codes
    for idx, i in enumerate(prog):
        if i.op in CC_POS and CC_POS[i.op] < len(i.ops) and i.ops[CC_POS[i.op]][0] == '#':
            v = i.ops[CC_POS[i.op]][1]
            if i.op in cc_ok and v not in cc_ok[i.op]:
                F.append(Finding('cc', idx, 'op%d condition code %#x: passed kernels have %s' % (i.op, v, ','.join('%#x' % x for x in sorted(cc_ok[i.op])))))

    # --- tokens / waits (linear walk: scopes are sequential, a scope must not leave anything pending, so no path merging is needed)
    pend: Dict[int, List[Tuple[int, Set[int], int, bool]]] = {t: [] for t in range(1, 9)}     # token -> [(index, dst halves, flags, is reload)]
    for idx, i in enumerate(prog):
        fl = flags_word(i)
        waits = [t for t in range(1, 9) if fl >> (23 + t) & 1] if flags_index(i) < len(i.ops) and pattern(i) is not None else []
        rd, wr = reads_writes(i)
        tok = (fl >> 20) & 0xf if pattern(i) is not None and i.op not in (602, 603, 597, 598, 599, 595, 478, 482, 706, 14404, 466, STORE_SPILL) else 0
        for t in waits:
            if not pend[t] and ('w%d' % t) not in hw_waits.get(i.op, ()) and not (i.op == STORE_SPILL and t == 8):      # a wait bit that the id carries in passed kernels as part of its base flags (the shifts: 0x1000000)
                F.append(Finding('token-never', idx, 'op%d waits token %d (bit %d) but nothing is pending on it' % (i.op, t, 23 + t)))
        if i.op in CF_NOWAIT:
            for t in range(1, 9):
                if pend[t]:
                    F.append(Finding('pending-cf', idx, 'op%d with token %d still pending (result of instruction %d)' % (i.op, t, pend[t][0][0])))
        if i.op in PUSH:
            for t in range(1, 9):
                if pend[t] and t not in waits:
                    F.append(Finding('pending-cf', idx, 'push with token %d pending that it does not wait for' % t))
        for t in range(1, 9):
            for (pi, dh, pf, isrl) in pend[t]:
                if t not in waits:
                    for hs, _d, _n in rd:
                        if hs & dh:
                            F.append(Finding('wait-read', idx, 'op%d reads a result of instruction %d (token %d) without waiting for it' % (i.op, pi, t)))
                            break
                    for hs in wr:
                        if hs & dh:
                            F.append(Finding('wait-overwrite', idx, 'op%d overwrites the destination of the pending load at instruction %d (token %d)' % (i.op, pi, t)))
                            break
        if i.op == STORE_SPILL:
            # the token-8 wait of op615 (flags 0x80700000) is part of the form: it counts as a wait only when the store reads a pending token-8 result (as the compiler's model has it)
            reads_pending = any(hs & dh for (_pi, dh, _pf, _r) in pend[8] for hs, _d, _n in rd)
            waits = [t for t in waits if t != 8 or reads_pending]
        for t in waits:
            if t == LOADS_TOKEN8 and pend[t] and i.op != STORE_SPILL:      # the constant wait of an op615 retires a batch without it being a wait the compiler placed: no bit-37 rule there (docs/BACKEND.md S6: mixed batches unknown)
                nonrl = [p for p in pend[t] if not p[3]]
                for p in pend[t]:
                    has = bool(p[2] >> 37 & 1)
                    last = nonrl and p is nonrl[-1]
                    if has and not last:
                        F.append(Finding('bit37', p[0], 'bit 37 on a producer that is not the last of its waited batch (batch waited at instruction %d)' % idx))
                    if last and not has:
                        F.append(Finding('bit37', p[0], 'the last producer of a waited batch lacks bit 37 (waited at instruction %d)' % idx))
            pend[t] = []
        if tok:
            if tok < 1 or tok > 8:
                F.append(Finding('token-dup', idx, 'token field %d is not 1..8' % tok))
            else:
                if tok != 8 and pend[tok]:
                    F.append(Finding('token-dup', idx, 'rld token %d is produced again while the result of instruction %d is pending' % (tok, pend[tok][0][0])))
                dst = set().union(*wr) if wr else set()
                pend[tok].append((idx, dst, fl, i.op == RELOAD))
        if i.op == 706:
            pass
    # --- dataflow: drops and promises over the CFG
    n = len(prog)
    succ = [[] for _ in range(n)]
    for idx, i in enumerate(prog):
        if i.op == 706:
            continue
        if idx + 1 < n:
            succ[idx].append(idx + 1)
        if i.op in JUMPS and i.label_ops in labels and labels[i.label_ops] < n:
            succ[idx].append(labels[i.label_ops])
    tuple_halves = set()                   # registers that are members of a pair / quad operand anywhere: tuple reads are not dropped member by member, so no promise is tracked for them
    for i in prog:
        for kd, nm in i.ops:
            if kd.startswith('Rx'):
                tuple_halves |= halves(kd, nm)
    loop_reads = {}
    for push, pop in pop_of.items():
        if kind.get(push) == 'loop':
            hs_all = set()
            for q in range(push + 1, pop):
                for hs, _d, _n in reads_writes(prog[q])[0]:
                    hs_all |= hs
            loop_reads[push] = hs_all
    IN_D = [set() for _ in range(n)]       # may-dropped halves
    IN_P = [set() for _ in range(n)]       # promised halves (read without the drop bit since the last write / drop)
    seen = [False] * n
    seen[0:1] = [True] if n else []
    changed = True
    rounds = 0
    viol_read, viol_kept = {}, {}
    while changed and rounds < 50:
        changed = False
        rounds += 1
        for idx in range(n):
            if not seen[idx]:
                continue
            i = prog[idx]
            D, P_ = set(IN_D[idx]), set(IN_P[idx])
            rd, wr = reads_writes(i)
            for hs, dr, _nop in rd:
                bad = hs & D
                if bad:
                    viol_read[idx] = (i.op, sorted(bad))
            wset = set().union(*wr) if wr else set()
            dropped_here = set()
            for hs, dr, _nop in rd:
                if dr:
                    dropped_here |= hs
            for hs, dr, nop in rd:
                if not dr and (load_index_promises or not nop) and len(hs) <= 2 and not (hs & tuple_halves):        # a tuple read (store data of a pair / quad) is not a promise: the generator drops tuples only when every member is dead
                    P_ |= hs
            P_ -= dropped_here
            kept = wset & P_
            if load_index_promises and kept and not any(kind.get(q) == 'loop' for q in before[idx]):      # loop-carried values are read without the drop bit all through the loop (the generator pins them)
                pass
            else:
                kept = set()
            if kept:
                viol_kept[idx] = (i.op, sorted(kept))
            D |= dropped_here
            D -= wset
            P_ -= wset
            if i.op in POP and True:
                # find the push of this pop (innermost of the stack before it)
                st = before[idx]
                if st:
                    push = st[-1]
                    if kind.get(push) == 'if':
                        D, P_ = D & IN_D[push], P_ & IN_P[push]
                    else:
                        P_ = (P_ & IN_P[push]) - loop_reads.get(push, set())       # what a loop body read without the drop bit (pinned values) promises nothing after the loop
            for s in succ[idx]:
                nd, npp = IN_D[s] | D, IN_P[s] | P_
                if not seen[s] or nd != IN_D[s] or npp != IN_P[s]:
                    IN_D[s], IN_P[s] = nd, npp
                    seen[s] = True
                    changed = True
    for idx, (op, bad) in sorted(viol_read.items()):
        F.append(Finding('read-dropped', idx, 'op%d reads %s after a last-use read dropped them' % (op, ','.join('R%d%s' % (h // 2, 'L' if h % 2 == 0 else 'H') for h in bad))))
    for idx, (op, bad) in sorted(viol_kept.items()):
        F.append(Finding('kept-overwritten', idx, 'op%d overwrites %s whose last read did not carry the last-use bit (the value is still expected to be live)' % (op, ','.join('R%d%s' % (h // 2, 'L' if h % 2 == 0 else 'H') for h in bad))))
    # --- stack frame
    slot_of = {}
    hi = 0
    for idx, i in enumerate(prog):
        if i.op in (STORE_SPILL, RELOAD):
            slot = i.ops[0][1] if i.op == STORE_SPILL else i.ops[2][1]
            if slot is None:
                continue
            slot_of[idx] = slot
            word = slot // 2
            hi = max(hi, word)
            if slot % 2:
                F.append(Finding('slot', idx, 'odd slot %#x' % slot))
            if word == 0 or 4 <= word <= 7:
                F.append(Finding('slot', idx, 'slot %#x is word %d (word 0 and words 4..7 are not for spills)' % (slot, word)))
            if frame is None or word >= frame:
                F.append(Finding('frame', idx, 'slot %#x (word %d) is outside the frame of %s words' % (slot, word, frame)))
    # a reload of web X from a slot that, on a path from a store of ANOTHER web to that slot, is reached without a store in between reads the other web's value (slot reused while live)
    stored_before = set()
    for idx, i in enumerate(prog):
        if i.op == STORE_SPILL and idx in slot_of:
            stored_before.add(slot_of[idx])
        if i.op == RELOAD and idx in slot_of and slot_of[idx] not in stored_before:
            F.append(Finding('slot', idx, 'reload of slot %#x that no earlier store wrote' % slot_of[idx]))
    flagged = set()
    for j, i in enumerate(prog):
        if i.op != STORE_SPILL or j not in slot_of:
            continue
        sl, web = slot_of[j], i.web
        seen_n = set()
        work = list(succ[j])
        while work:
            q = work.pop()
            if q in seen_n:
                continue
            seen_n.add(q)
            iq = prog[q]
            if iq.op == STORE_SPILL and slot_of.get(q) == sl:
                continue                                  # overwritten again: the path ends here
            if iq.op == RELOAD and slot_of.get(q) == sl and (iq.web is None or web is None or iq.web != web) and q not in flagged:
                flagged.add(q)
                F.append(Finding('slot', q, 'slot %#x is reloaded as web %s but the last store on a path to it (instruction %d) was web %s: slot reused while the value was live' % (sl, iq.web, j, web)))
            work.extend(succ[q])
    if hi and frame is not None and frame != ((hi + 1) + 3) // 4 * 4:
        F.append(Finding('frame', len(prog), 'frame %d words but the highest word %d needs %d' % (frame, hi, ((hi + 1) + 3) // 4 * 4)))
    return F


def check_file(path: str, load_index_promises: bool = False) -> List[Finding]:
    return check(open(path).read(), load_index_promises=load_index_promises)


def main(argv=None):
    a = (argv or sys.argv)[1:]
    rc = 0
    old = '--old-index-policy' in a
    for p in [x for x in a if not x.startswith('--')]:
        f = check_file(p, old)
        print('%s: %s' % (p, 'ok' if not f else '%d finding(s)' % len(f)))
        for x in f[:20]:
            print('   ', x)
        rc |= bool(f)
    return rc


if __name__ == '__main__':
    sys.exit(main())

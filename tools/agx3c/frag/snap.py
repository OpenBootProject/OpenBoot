# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Capture-schedule adoption (the second half of "equal after register renaming").

Our back end selects the instructions of a fragment program (isel), allocates registers, sets last-use / hint words and the token waits with the rules of the compute kernels. Apple's compiler
chose other registers, another instruction ORDER and other hint words (#0x10 / #0x20 / #0x0 on sources, #0x20 / #0x0 on destinations) for the same instructions: fs_vary has the same twelve
instructions as ours but interleaves them differently, and the hint words are not understood (the open-questions list E22.2). To get the BYTES of the capture we do this, and nothing else:

  1. our listing L and a captured program T (frag/data/render_capture.json, the dis text of the captured main program) are turned into labelled data-flow graphs: a node per instruction with its
     signature = (id, every operand that is not a register, not a flags word and not a modifier word, the kind of every register operand: R / RL / RH / tuple), edges = which instruction
     defined each half of each source register, plus an order chain through the instructions whose order is observable (pixel wait, store, release, end);
  2. if the two graphs are ISOMORPHIC (same instructions, same data flow, same constants except the declared data operands of roles.DATA), the program is "equal after register renaming and
     scheduling" to T, and T's listing (its order, registers and hint words) with the data operands of L is the result: S;
  3. otherwise there is no snap and L stays as the compiler wrote it.

So S differs from L only in schedule, register names and hint / wait words; the instruction semantics are L's (the isomorphism is checked, `isomorphic()` is also a test).
Several captures can match (fs_min, fs_min2, fs_const share their shape): the one whose data operands equal L's wins, then the one with the fewest substitutions, then the first by name.
"""
import re
from typing import Dict, List, NamedTuple, Optional, Tuple

from tools.agx3c.frag import roles as R


class Node(NamedTuple):
    idx: int
    op: int
    toks: Tuple[str, ...]
    sig: tuple
    deps: tuple          # per source operand position: (pos, definer idx or -1 per half); then the order-chain predecessor
    data: tuple          # (pos, token) of the data operands


def parse_listing(lines: List[str]) -> List[Tuple[int, Tuple[str, ...]]]:
    out = []
    for raw in lines:
        ln = raw.split(';')[0].strip()
        if not ln:
            continue
        m = re.match(r'^op(\d+)\s*(.*)$', ln)
        if not m:
            raise ValueError('cannot parse %r' % raw)
        rest = m.group(2).strip()
        out.append((int(m.group(1)), tuple(t.strip() for t in rest.split(',')) if rest else ()))
    return out


def build_graph(prog) -> Optional[List[Node]]:
    """None when an instruction has no known operand pattern (then nothing can be proven isomorphic)"""
    writer = {}          # half -> node idx
    last_side = -1
    nodes = []
    for i, (op, toks) in enumerate(prog):
        pat = R.pattern(op, len(toks))
        if pat is None:
            return None
        sig = [op]
        deps = []
        data = []
        for p, ch in enumerate(pat):
            t = toks[p]
            if ch == 'd':
                sig.append(('d', _kind(t)))
            elif ch in 'sS':
                if ch == 's' and R.is_reg(t):
                    sig.append(('s', _kind(t)))
                    deps.append((p, tuple(writer.get(h, -1) for h in R.halves(t))))
                elif ch == 'S':
                    sig.append(('S', _kind(t)))
                    deps.append((p, tuple(writer.get(h, -1) for h in R.halves(t))))
                else:
                    sig.append(('u', t))                 # uniform window: part of the form
            elif ch == 'r':
                sig.append(('r', t))
            elif ch == '#':
                if p in R.DATA.get(op, ()):
                    data.append((p, t))
                    sig.append(('data',))
                elif _is_flags_or_mod(pat, p):
                    pass
                else:
                    sig.append(('i', t))
            else:
                sig.append((ch, t))
        if op in R.SIDE:
            deps.append((-1, (last_side,)))
            last_side = i
        for p, ch in enumerate(pat):
            if ch == 'd':
                for h in R.halves(toks[p]):
                    writer[h] = i
        nodes.append(Node(i, op, toks, tuple(sig), tuple(deps), tuple(data)))
    return nodes


def _kind(t):
    return 'R' + t[-1] if t[-1] in 'LH' and R.is_reg(t) else ('Rx' + str(1 + t.count('_R')) if '_R' in t else 'R')


def _is_flags_or_mod(pat, p):
    """a '#' directly after a d / S (its flags word) or after an s (its modifier word)"""
    return p > 0 and pat[p - 1] in 'dsS'


def isomorphic(L: List[Node], T: List[Node], limit: int = 400000) -> Optional[List[int]]:
    """-> phi (L index -> T index) or None"""
    if len(L) != len(T):
        return None
    if sorted(map(repr, (n.sig for n in L))) != sorted(map(repr, (n.sig for n in T))):
        return None
    by_sig: Dict[tuple, List[int]] = {}
    for n in T:
        by_sig.setdefault(n.sig, []).append(n.idx)
    phi = [-1] * len(L)
    used = [False] * len(T)
    steps = [0]

    def deps_ok(j, t):
        a, b = L[j].deps, T[t].deps
        if len(a) != len(b):
            return False
        for (pa, da), (pb, db) in zip(a, b):
            if pa != pb or len(da) != len(db):
                return False
            for x, y in zip(da, db):
                if (x < 0) != (y < 0) or (x >= 0 and phi[x] != y):
                    return False
        return True

    def rec(j):
        if j == len(L):
            return True
        steps[0] += 1
        if steps[0] > limit:
            return False
        for t in by_sig.get(L[j].sig, ()):
            if used[t] or not deps_ok(j, t):
                continue
            phi[j] = t
            used[t] = True
            if rec(j + 1):
                return True
            used[t] = False
            phi[j] = -1
        return False

    return phi if rec(0) else None


class Snap(NamedTuple):
    listing: List[str]          # adopted listing (instruction lines)
    capture: str                # item name of the template
    scenes: list
    substituted: int            # data operands that differ from the capture's
    phi: List[int]


def snap(listing_lines: List[str], captures: dict, only: Optional[str] = None) -> Optional[Snap]:
    """try every captured fragment program; `captures` = frag.captures.snapshot()['programs']"""
    if any(l.split(';')[0].strip().endswith(':') or '@' in l.split(';')[0] for l in listing_lines):
        return None                      # control flow: no captured fragment program branches (E21.6), nothing to adopt
    prog = parse_listing(listing_lines)
    L = build_graph(prog)
    if L is None:
        return None
    best = None
    ids = sorted(p[0] for p in prog)
    for name in sorted(captures):
        if only and name != only:
            continue
        cap = captures[name]
        tprog = [x for x in parse_listing(cap['listing'])] if not any('undecodable' in l for l in cap['listing']) else None
        if tprog is None or sorted(p[0] for p in tprog) != ids:
            continue
        T = build_graph(tprog)
        if T is None:
            continue
        phi = isomorphic(L, T)
        if phi is None:
            continue
        # substitute the data operands of L into T's lines
        new = [list(toks) for _op, toks in tprog]
        diff = 0
        for j, n in enumerate(L):
            t = phi[j]
            tn = T[t]
            for (p, tok), (p2, tok2) in zip(n.data, tn.data):
                if tok != tok2:
                    diff += 1
                new[t][p2] = tok
        lines = ['op%d %s' % (tprog[k][0], ', '.join(new[k])) if new[k] else 'op%d' % tprog[k][0] for k in range(len(new))]
        cand = Snap(lines, name, cap['scenes'], diff, phi)
        if best is None or cand.substituted < best.substituted:
            best = cand
    return best

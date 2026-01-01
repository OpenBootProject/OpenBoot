# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Static store -> reload distance of a listing (k25, hardware FAIL 2026-11-21): the smallest number of instructions between a stack store (op615) and a reload (op14982) of the same
stack word in listing order, as a straight line (labels cost nothing, the count runs on through them: the fall-through path; paths that arrive by a jump or a back edge are what the interpreter's strict
mode, Machine.stack_gap, sees). Used by the tests and by the k8 generator.

    min_distance(text) -> smallest distance or None (no pair)      pairs(text) -> [(store line index, reload line index, word, distance)]
"""
import re

GAP = 4         # hardware: distance 1 fails (k25), 5 passes (k23); 2..4 unknown, treated as unsafe (be/agx3_ir.h AGX3_ST_LD_GAP_DEFAULT)


def _instrs(text):
    for ln in text.splitlines():
        s = ln.split(';')[0].strip() if not ln.startswith('op') else ln.split(' ; ')[0].split('  ;')[0].strip()
        if s:
            yield s


def pairs(text):
    out, last, n = [], {}, 0
    for s in _instrs(text):
        if s.endswith(':'):                     # a label is no instruction; the count runs on through it (the fall-through path), jump paths are the interpreter's job
            continue
        n += 1
        m = re.match(r'op615 #(0x[0-9a-f]+),', s)
        if m:
            last[int(m.group(1), 16)] = n
            continue
        m = re.match(r'op14982 R\d+, #0x[0-9a-f]+, #(0x[0-9a-f]+),', s)
        if m:
            w = int(m.group(1), 16)
            if w in last:
                out.append((last[w], n, w, n - last[w]))
    return out


def min_distance(text):
    p = pairs(text)
    return min(d for _a, _b, _w, d in p) if p else None

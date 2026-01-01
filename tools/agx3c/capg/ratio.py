#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ratio.py SWEEPDIR [N] : static instruction counts of every PASS shader of a sweep (SWEEPDIR/lst/<id>.txt) against Apple's program of gpudb corpus O
(o_<id>; blob 1 for a pixel shader, else 0). Nops and Apple's preamble (everything up to the first op706 within the first 8 instructions) are not counted.
Prints the N worst ratios ours / Apple (default 25) and the totals per stage."""
import sqlite3, re, sys, collections
db = sqlite3.connect('./scratch/gpudb/gpu.sqlite')
d = sys.argv[1]; N = int(sys.argv[2]) if len(sys.argv) > 2 else 25
res = [l.rstrip('\n').split('\t') for l in open(d + '/res.tsv') if l.strip()]
def apple(sid):
    rows = [op for (op,) in db.execute("select i.opcode_id from insns i join shaders s on s.sha256=i.shader_sha where s.scene=? and s.blob=? order by i.offset",
                                         ('o_' + sid, 1 if sid.endswith('.ps') else 0))]
    if not rows: return None
    for k in range(min(8, len(rows))):
        if rows[k] == 706: rows = rows[k + 1:]; break
    return sum(1 for op in rows if op != 14404)
def ours(sid):
    try: return sum(1 for l in open(f'{d}/lst/{sid}.txt') if re.match(r'\s*op\d+', l) and not re.match(r'\s*op14404\b', l))
    except FileNotFoundError: return None
out = []; tot = collections.defaultdict(lambda: [0, 0, 0])
for r in res:
    if r[2] != 'PASS': continue
    a, o = apple(r[0]), ours(r[0])
    if not a or not o: continue
    out.append((o / a, o, a, r[0])); t = tot[r[1]]; t[0] += o; t[1] += a; t[2] += 1
out.sort(reverse=True)
for x in out[:N]: print('%6.2f  %5d %5d  %s' % x)
for st, t in sorted(tot.items()): print('%s: %d shaders, ours %d, Apple %d, ratio %.2f' % (st, t[2], t[0], t[1], t[0] / t[1]))

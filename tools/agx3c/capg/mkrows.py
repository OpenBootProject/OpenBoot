#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""mkrows.py CASE:OPID[,OPID...] ... : read dismetallib listings (dir given by DIS env, default /tmp/scratch/dis) and print capg_rows.tsv lines
(id TAB operands TAB hex TAB case@offset) for the listed ids; each distinct (id, operands, hex) once."""
import os, re, sys
D = os.environ.get('DIS', '/tmp/scratch/dis')
seen = set()
for a in sys.argv[1:]:
    case, ids = a.split(':'); ids = set(int(x) for x in ids.split(','))
    prog = -1
    for ln in open(os.path.join(D, case + '.txt')):
        if ln.startswith('== program'): prog += 1; continue
        m = re.match(r'([0-9a-f]{4})\s+(\d+) op(\d+) (.*?)\s*(?:   ; [^;]*)?; ([0-9a-f]+)$', ln.rstrip())
        if not m: continue
        off, n, op, ops, hx = m.groups()
        ops = re.sub(r'\s*;.*$', '', ops)
        if int(op) in ids:
            ops = ops.replace(', ', ',')
            k = (op, ops, hx)
            if k in seen: continue
            seen.add(k)
            print('%s\t%s\t%s\t%s p%d@%s' % (op, ops, hx, case, prog, off))

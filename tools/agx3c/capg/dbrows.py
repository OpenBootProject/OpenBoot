#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""dbrows.py OPID[,OPID...] [LEN] : gpudb rows of the given ids as capg_rows lines (id TAB operands TAB hex TAB corpus-sha@offset), each distinct (id, operands, hex) once."""
import sqlite3, sys
ids = [int(x) for x in sys.argv[1].split(',')]
ln = int(sys.argv[2]) if len(sys.argv) > 2 else None
c = sqlite3.connect('./scratch/gpudb/gpu.sqlite')
seen = set()
for i in ids:
    for sha, off, ops, l, hx, cp in c.execute('select shader_sha, offset, operands, length, bytes, corpus from insns where opcode_id=? order by corpus, shader_sha, offset', (i,)):
        if ln and l != ln: continue
        ops = ops.replace(', ', ',')
        k = (i, ops, hx)
        if k in seen: continue
        seen.add(k)
        print('%d\t%s\t%s\t%s-%s@%04x' % (i, ops, hx, cp, sha[:8], off))

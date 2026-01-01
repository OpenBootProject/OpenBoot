#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""disrows.py LABEL FILE.dis OPID[,OPID...] : capg_rows lines (id, operands, bytes, source) for the instructions of the given op ids in an agxoracle pipelines.dis (program 1 = the
fragment / kernel program unless --all); one row per distinct (operands, bytes).  Section 19."""
import re, sys
label, path, ids = sys.argv[1], sys.argv[2], {int(x) for x in sys.argv[3].split(',')}
prog, seen = -1, set()
for l in open(path):
    m = re.match(r'== program (\d+)', l)
    if m:
        prog = int(m.group(1)); continue
    m = re.match(r'([0-9a-f]{4})\s+\d+ op(\d+) (.*?)\s*(?:;\s*\w[^;]*)?;\s*([0-9a-f]+)\s*$', l.rstrip('\n'))
    if not m or (prog != 1 and '--all' not in sys.argv) or int(m.group(2)) not in ids:
        continue
    ops = re.sub(r'\s+', '', m.group(3))
    key = (m.group(2), ops, m.group(4))
    if key in seen:
        continue
    seen.add(key)
    print('%s\t%s\t%s\toracle %s@%s' % (m.group(2), ops, m.group(4), label, m.group(1)))

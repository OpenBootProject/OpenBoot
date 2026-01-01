# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import re, sys, glob
rows, seen = [], set()
files = sorted(glob.glob('./scratch/psuav/probes/out/*/p6/pipelines.dis')) + sorted(glob.glob('./scratch/gg5spec/probes/out/fs_*/f5/pipelines.dis'))
for f in files:
    case = f.split('/')[-3]
    prog = -1
    for ln in open(f):
        m = re.match(r'== program (\d+)', ln)
        if m: prog = int(m.group(1)); continue
        if prog != 1: continue
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ op(\d+) (.*?)\s*;.*;\s*([0-9a-f]+)\s*$', ln) or re.match(r'\s*[0-9a-f]{4}\s+\d+ op(\d+) (.*?)\s*;\s*([0-9a-f]+)\s*$', ln)
        if not m: continue
        op, opd, hx = m.group(1), m.group(2).strip(), m.group(3)
        if op in ('706',): continue
        if hx in seen: continue
        seen.add(hx); rows.append((op, opd, hx, 'psuav:' + case))
print('# PSUAV oracle rows: fragment programs of ./scratch/psuav/probes/p6.metal and ./scratch/gg5spec/probes/f5.metal (G17X oracle on the M1, MTL_SHADER_CACHE_SIZE=0); test_capg_bytes')
for r in rows: print('\t'.join(r))

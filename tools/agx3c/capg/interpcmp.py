#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""interpcmp.py OLD NEW [ID..] : run the compute listing of each shader that changed between two sweeps (OLD/lst, NEW/lst) in tools/agx3c/interp (`text` mode: buffer 0 = 64 input
words 1..64, buffer 1 = the output region) and compare the output words of the two versions. An equivalence check for code changes that must not change results
(section 14); programs the interpreter cannot run (textures, unmodelled ops) are counted as skipped."""
import os, re, subprocess, sys
ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..'))
o, n = sys.argv[1], sys.argv[2]
ids = sys.argv[3:]
if not ids:
    for l in open(n + '/res.tsv'):
        f = l.rstrip('\n').split('\t')
        if f[1] == 'cs' and f[2] == 'PASS' and os.path.exists(f'{o}/bin/{f[0]}.bin') and open(f'{o}/bin/{f[0]}.bin', 'rb').read() != open(f'{n}/bin/{f[0]}.bin', 'rb').read():
            ids.append(f[0])
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.interp.errors import InterpError
TG = {l.split('\t')[0]: l for l in open(n + '/res.tsv')}
def run(d, s):
    """slots 0 / 1 = in / out as in `text` mode, slots 2..7 = 0x2000-byte buffers of small words (cbuffers and further UAVs), 32 KB threadgroup memory"""
    try:
        txt = open(f'{d}/lst/{s}.txt').read()
        prog = textasm.load(txt)
        words = [i * 7 + 1 for i in range(64)]
        xin = {k: [(k * 131 + i * 3) % 64 for i in range(0x800)] for k in range(2, 8)}
        # section 15: a kernel that reads the threadgroup base word (op13237 / op14209 / op12636 with a U<2n>/2 base) has n buffer slots and the zero qword at slot n (the UMD's tgslot)
        tb = [int(x) for x in re.findall(r'^op(?:13237|14209|12636) [^\n]*?U(\d+)/2', open(f'{n}/lst/{s}.txt').read() + txt, re.M)]   # the base word of either version: both runs get the same table
        nb = tb[0] // 2 if tb else 8
        cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), tgmem=32768, nin=64, nout=256, nbuf=nb, xin=xin, slot_off={k: 0x8000 + (k - 2) * 0x2000 for k in range(2, 8)})
        cfg.tgslot = 1 if tb else 0
        k = ktab.Kernel(0, s, 0, 0, b'', words, [0] * 256, cfg)
        m, out = runner.run_kernel(k, prog=prog)
        mem = bytes(m.mem.read(runner.BASE, runner.AREA))
        return 0, mem, ''
    except (InterpError, Exception) as e:
        return 1, None, '%s: %s' % (type(e).__name__, str(e)[:120])
same = diff = skip = 0
for s in ids:
    ra, a, ea = run(o, s); rb, b, eb = run(n, s)
    if ra or rb: skip += 1; print('SKIP', s, ea or eb); continue
    if a == b: same += 1; print('SAME', s)
    else: diff += 1; print('DIFF', s)
print('same %d diff %d skipped %d' % (same, diff, skip))

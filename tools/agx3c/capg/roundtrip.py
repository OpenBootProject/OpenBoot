#!./scratch/agxmetal-g17x/emu/uv/bin/python -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# roundtrip.py SWEEPDIR [ID..] : decode every compute program of a sweep (SWEEPDIR/res.tsv, bin/<id>.bin, lst/<id>.txt) with Apple's decoder and compare it with our listing (CAPTURE-G-COMPILER.md section 11)
import os, sys, re
H = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, os.path.join(H, '..', '..', 'agx3asm')); sys.path.insert(0, H)
import agx3mc, agx3mcasm
from dismetallib import disasm
asm = agx3mcasm.McAsm(agx3mc.AGX3MC())
d = sys.argv[1]
STAGES = os.environ.get('RT_STAGES', 'cs').split(',')
ids = sys.argv[2:] or [l.split('\t')[0] for l in open(d + '/res.tsv') if l.split('\t')[2] == 'PASS' and l.split('\t')[1] in STAGES]
bad = 0; n = 0
norm = lambda t: re.sub(r'(op4(78|82)#0x0),.*', r'\1,L', re.sub(r'\s+', '', t))
for s in ids:
    lst = [norm(l) for l in open(f'{d}/lst/{s}.txt') if l.startswith('op')]
    text = open(f'{d}/bin/{s}.bin', 'rb').read()
    dec = [norm(t.split(';')[0]) for o, nn, t, _ in disasm(asm, text)]
    dec = [x for x in dec if not x.startswith('op14404')]
    lst = [x for x in lst if not x.startswith('op14404')]
    n += 1
    if len(dec) == len(lst) + 8 and dec[0].startswith('op2550') and dec[7].startswith('op15677'):
        dec = dec[8:]          # pixel: the fs_tex template (8 instructions) is prepended to our body
    if dec != lst and any(a != b for a, b in zip(lst, dec)) or len(dec) != len(lst):
        bad += 1
        if len(lst) != len(dec): print(s, 'length', len(lst), len(dec))
        for i, (a, b) in enumerate(zip(lst, dec)):
            if a != b: print(s, i, 'ours', a, 'dec', b)
print('roundtrip', n - bad, '/', n)

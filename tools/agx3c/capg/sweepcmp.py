#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
#!/usr/bin/env python3
# cmp.py OLD NEW : every shader PASS in OLD must be PASS in NEW with identical bin; print gains/losses
import sys, os
o, n = sys.argv[1], sys.argv[2]
def rd(d): return {l.split('\t')[0]: l.split('\t')[2] for l in open(d + '/res.tsv') if l.strip()}
a, b = rd(o), rd(n)
bad = 0
for s in a:
    if a[s] == 'PASS':
        if b.get(s) != 'PASS': print('LOST', s); bad += 1; continue
        if open(f'{o}/bin/{s}.bin', 'rb').read() != open(f'{n}/bin/{s}.bin', 'rb').read(): print('CHANGED', s); bad += 1
for s in b:
    if b[s] == 'PASS' and a.get(s) != 'PASS': print('GAIN', s)
print('regressions', bad)

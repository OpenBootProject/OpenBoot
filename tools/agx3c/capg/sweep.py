#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
#!/usr/bin/env python3
# sweep.py COV OUTDIR : run agx3cov on every corpus shader, write OUTDIR/res.tsv + OUTDIR/bin/<id>.bin + OUTDIR/lst/<id>.txt
import os, sys, subprocess, re
from concurrent.futures import ThreadPoolExecutor
cov, out = sys.argv[1], sys.argv[2]
C = './scratch/agx-cov-corpus'
os.makedirs(out + '/bin', exist_ok=True); os.makedirs(out + '/lst', exist_ok=True)
rows = [l.rstrip('\n').split('\t') for l in open(C + '/manifest.tsv')]
def one(r):
    sid, st = r[0], r[1]
    env = dict(os.environ, AGX3COV_OUT=f'{out}/bin/{sid}.bin', AGX3COV_LIST=f'{out}/lst/{sid}.txt')
    try:
        p = subprocess.run([cov, st, f'{C}/dxil/{sid}.dxbc'], capture_output=True, text=True, timeout=120, env=env)
        l = (p.stdout.strip().splitlines() or ['CRASH\t\t\tno output rc %d' % p.returncode])[-1]
    except subprocess.TimeoutExpired:
        l = 'TIMEOUT\t\t\t'
    return sid + '\t' + st + '\t' + l
with ThreadPoolExecutor(16) as ex: res = list(ex.map(one, rows))
open(out + '/res.tsv', 'w').write('\n'.join(res) + '\n')
n = sum(1 for x in res if x.split('\t')[2] == 'PASS')
by = {}
for x in res:
    f = x.split('\t'); by.setdefault(f[1], [0, 0]); by[f[1]][1] += 1; by[f[1]][0] += f[2] == 'PASS'
print('PASS', n, '/', len(res), by)

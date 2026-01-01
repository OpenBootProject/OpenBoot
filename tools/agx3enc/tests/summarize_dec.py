#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Per-family decode tables from the result files of build-port/test_dec.
    python tests/summarize_dec.py OUTDIR NAME=RESULT.tsv[,RESULT2.tsv] ...      e.g. corpus=oA.tsv  sweep=oR1.tsv
Result row: group source id hex status detail. Status: OK (opcode + operands + size as the oracle, round trip decode->encode equal), RT-DIFF (decode equal, re-encoding differs),
DIFF (decode differs), NODEC (port refuses, oracle decodes; detail says whether a stubbed determination test stopped it), EXTRA (port decodes, oracle refuses), BOTH-NODEC.
Family = mnemonic of idnames.tsv (the id column is the oracle opcode for corpus rows; random rows have no id: the family is taken from the id of the first row with the same bytes)."""
import collections, os, sys
out = sys.argv[1]
names = {}
for ln in open(os.environ.get('AGX3_IDNAMES', './scratch/agx3enc-corpus/idnames.tsv')):
    a = ln.rstrip('\n').split('\t')
    if len(a) >= 2: names[int(a[0])] = a[1]
os.makedirs(out, exist_ok=True)
COLS = ['OK', 'RT-DIFF', 'DIFF', 'NODEC-unported-test', 'NODEC-other', 'EXTRA', 'BOTH-NODEC']
for spec in sys.argv[2:]:
    name, files = spec.split('=')
    fam = collections.defaultdict(collections.Counter); ids = collections.defaultdict(set)
    tot = collections.Counter()
    for f in files.split(','):
        for ln in open(f):
            r = ln.rstrip('\n').split('\t')
            if len(r) < 5: continue
            st = r[4]; det = r[5] if len(r) > 5 else ''
            if st == 'NODEC': st = 'NODEC-unported-test' if 'unported' in det else 'NODEC-other'
            oid = int(r[2]) if r[2].lstrip('-').isdigit() else -1
            key = (names.get(oid) or 'id%d' % oid) if oid >= 0 else 'random(no id)'
            fam[key][st] += 1; tot[st] += 1
            if oid >= 0: ids[key].add(oid)
    with open(os.path.join(out, 'dec_%s_per_family.tsv' % name), 'w') as f:
        f.write('family\tn\t' + '\t'.join(COLS) + '\n')
        for k in sorted(fam):
            f.write('%s\t%d\t%s\n' % (k, sum(fam[k].values()), '\t'.join(str(fam[k][c]) for c in COLS)))
        f.write('TOTAL\t%d\t%s\n' % (sum(tot.values()), '\t'.join(str(tot[c]) for c in COLS)))
    print(name, dict(tot))

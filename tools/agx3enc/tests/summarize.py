#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Per-family tables from the result files of build-port/test_ref.
    python tests/summarize.py OUTDIR NAME=RESULT.tsv[:weight] ...      e.g. corpus=R_A_capture.tsv,R_A_ktab.tsv  sweep=R_sweep.tsv  compiler=R_C_comp.tsv,R_C_ktab.tsv
Result row: group source id hex opcode status got.  family = mnemonic of idnames.tsv; ids without a name are their own family ("id<N>")."""
import collections, os, sys
out = sys.argv[1]
names = {}
for ln in open(os.environ.get('AGX3_IDNAMES', './scratch/agx3enc-corpus/idnames.tsv')):
    a = ln.rstrip('\n').split('\t')
    if len(a) >= 2: names[int(a[0])] = a[1]
def fam(o):
    return names.get(o) or 'id%d' % o
os.makedirs(out, exist_ok=True)
tot = {}
for spec in sys.argv[2:]:
    name, files = spec.split('=')
    rows = []
    for f in files.split(','):
        rows += [l.rstrip('\n').split('\t') for l in open(f)]
    fam_c = collections.defaultdict(collections.Counter)
    grp_c = collections.defaultdict(collections.Counter)
    for r in rows:
        oid = int(r[2]) if r[2].lstrip('-').isdigit() else -1
        opc = int(r[4])
        key = fam(oid) if oid >= 0 else 'unparsed'
        fam_c[key][r[5]] += 1
        grp_c[r[0].split('|')[0]][r[5]] += 1
    allc = collections.Counter()
    with open(os.path.join(out, '%s_per_family.tsv' % name), 'w') as f:
        f.write('family\tn\tequal_original\tequal_oracle_only\tdiffer\trefuse\tnot_decodable\n')
        for k in sorted(fam_c):
            c = fam_c[k]; allc.update(c)
            f.write('%s\t%d\t%d\t%d\t%d\t%d\t%d\n' % (k, sum(c.values()), c['OK'], c['ORACLE'], c['DIFF'], c['REFUSE'], c['NODEC']))
    with open(os.path.join(out, '%s_per_group.tsv' % name), 'w') as f:
        f.write('group\tn\tequal_original\tequal_oracle_only\tdiffer\trefuse\tnot_decodable\n')
        for k in sorted(grp_c):
            c = grp_c[k]
            f.write('%s\t%d\t%d\t%d\t%d\t%d\t%d\n' % (k, sum(c.values()), c['OK'], c['ORACLE'], c['DIFF'], c['REFUSE'], c['NODEC']))
    tot[name] = allc
    print('%s: n %d equal-to-original %d equal-to-oracle-only %d differ %d refuse %d not-decodable %d' % (name, sum(allc.values()), allc['OK'], allc['ORACLE'], allc['DIFF'], allc['REFUSE'], allc['NODEC']))

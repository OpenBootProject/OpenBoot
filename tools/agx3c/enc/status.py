# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Per-id status table for docs/ENCODER.md: `python3 -m tools.agx3c.enc.status > table.md`."""
import sys

from . import report
from . import table as T
from .decode import DESIGN_IDS
from .encode import default_encoder


def dom_summary(tab, op):
    """register operands of the id: 'Ra full R0,R2 half 64' = union over the variants of the full-kind domain (listed when <= 6, else a range) and the number of half registers"""
    d = {}
    for v in tab.ids[op]:
        for f in v.fields:
            if isinstance(f, T.Field) and f.kind == 'reg':
                for k, u in f.dom.items():
                    d.setdefault((f.opi, f.role, k), set()).update(u)
    parts = []
    for (opi, role, k), s in sorted(d.items()):
        s = sorted(s)
        if k == 'full' or k.startswith('multi'):
            txt = ','.join('R%d' % u for u in s) if len(s) <= 6 else 'R%d-R%d (%d)' % (s[0], s[-1], len(s))
            parts.append('o%d.%s %s %s' % (opi, role, k, txt))
        else:
            parts.append('o%d.%s half %d' % (opi, role, len(s)))
    return '; '.join(parts)


def usable(row, nforms):
    if row.random_fail == 0 and row.corpus_pass == row.corpus_total:
        return 'table-usable: any operands inside the need domains'
    if nforms:
        return 'exact tuples only (forms file)'
    return 'no (no corpus tuple)'


def main():
    enc = default_encoder()
    tab = enc.tab
    per = report.reencode('exact-first', True, restrict=True)
    perg = report.reencode('generic', True, restrict=True)
    nforms = {}
    for (op, _k) in enc.forms:
        nforms[op] = nforms.get(op, 0) + 1
    print('| id | name | design | variants (lengths) | forms | corpus pass (verify) | random pass / fail | kernel re-encode exact-first / table-only (gated) | encoder answers | source/dest register domains in the table |')
    print('|---|---|---|---|---|---|---|---|---|---|')
    for op in sorted(tab.ids):
        r = enc.verify[op]
        lens = sorted({v.length for v in tab.ids[op]})
        c, g = per.get(op), perg.get(op)
        k = '%d/%d / %d/%d' % (c['exact'] + c['with_length'], c['total'], g['exact'] + g['with_length'], g['total']) if c else '-'
        print('| %d | %s | %s | %d (%s) | %d | %d/%d | %d / %d | %s | %s | %s |' % (
            op, tab.mnemonic.get(op, ''), 'yes' if op in DESIGN_IDS else '', len(tab.ids[op]), ','.join(map(str, lens)), nforms.get(op, 0),
            r.corpus_pass, r.corpus_total, r.random_pass, r.random_fail, k, usable(r, nforms.get(op, 0)), dom_summary(tab, op)))


if __name__ == '__main__':
    sys.exit(main())

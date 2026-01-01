# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The request list for the reverse-engineering session: operand tuples the compiler's stage-1 table needs and that are neither `exact` nor `table-usable` (SUPERSEDED by E17 in the open-questions list: the real refusals of the compiler output are listed in inventory/enc-vs-blackbox.tsv).
`python3 -m tools.agx3c.enc.request [OUT.tsv]` writes the tuples (columns: id, operands, purpose); the analysis adds them to agx3-encodings.forms.tsv
(`gen_encodings.py ... --forms`) and widens the select domains. Committed copy: data/re-request-forms.tsv."""
import os
import sys

from . import design_forms as DF
from . import table as T
from .encode import Unencodable, default_encoder

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, 'data', 're-request-forms.tsv')

SWEEP = ['R1', 'R5', 'R9', 'R31', 'R64', 'R125']        # source register values per register operand, one operand at a time on the design seed
SWEEP_HALF = ['R3L', 'R3H', 'R70L']


def _is_src(tok):
    return tok.startswith('R') and tok[1:2].isdigit()


def tuples():
    enc = default_encoder()
    out, seen = [], set()

    def add(op, ops, why):
        key = (op, tuple(ops))
        if key in seen:
            return
        seen.add(key)
        try:
            r = enc.encode(op, ops)
            if r.confidence in ('exact', 'single-operand-proven') and why.startswith('design'):
                return                                          # already usable: not requested
        except Unencodable:
            pass
        out.append((op, ops, why))
    for what, op, tmpl in DF.FORMS:
        for a in 'AB':
            ops = DF.instantiate(tmpl, DF.ASSIGN[a])
            add(op, ops, 'design form %s (%s), registers %s' % (what, tmpl, a))
        base = DF.instantiate(tmpl, DF.ASSIGN['A'])
        for i, t in enumerate(base):
            if _is_src(t) and i > 0 and not (t.endswith('L') or t.endswith('H')) and i != 0:
                for r in SWEEP:
                    o = list(base)
                    o[i] = r
                    add(op, o, 'source register sweep, operand %d of %s' % (i, what))
    # lddev (13555): the flags / register / uniform / offset grid around the proven shapes
    for flags in ('#0x800000', '#0x1800000', '#0x2000800000', '#0x2001800000'):
        for rd in ('R0', 'R5', 'R70'):
            for ra in ('R1', 'R5', 'R70'):
                for u in ('U2/8', 'U10/8'):
                    add(13555, [rd, flags, '#0x20000812', u, '#0x0', ra, '#0x0', '#0x0', '#0x4'], 'lddev flags x registers x uniform grid')
    for off in ('#0x4', '#0x40', '#0xfc', '#0x100', '#0x1000', '#0x10000'):
        add(13555, ['R4', '#0x800000', '#0x20000812', 'U2/8', '#0x0', 'R1', '#0x0', off, '#0x4'], 'lddev immediate offset sweep')
    # stdev (17333)
    for flags in ('#0x80000010', '#0x10', '#0x81000010', '#0x80000000'):
        for rs in ('R0', 'R5', 'R70'):
            for ri in ('R1', 'R5', 'R70'):
                add(17333, [rs, flags, '#0x20000812', 'U2/8', '#0x0', ri, '#0x10', '#0x0', '#0x4'], 'stdev flags x registers grid')
    # spill (S6)
    for w in ('#0x2', '#0x4', '#0x10', '#0x7e'):
        add(615, [w, '#0x0', '#0x80700000', 'R4', '#0x10'], 'spill store word index sweep')
        add(14982, ['R4', '#0x800000', w, '#0x0', '#0x800000'], 'spill reload word index sweep')
    return out


def write(path=OUT):
    t = default_encoder().tab
    rows = tuples()
    with open(path, 'w') as fh:
        fh.write('id\toperands\tpurpose\n')
        for op, ops, why in rows:
            assert len(ops) == t.arity(op), (op, ops)
            fh.write('%d\t%s\t%s\n' % (op, ', '.join(ops), why))
    return len(rows)


def main():
    n = write(sys.argv[1] if len(sys.argv) > 1 else OUT)
    print('%d tuples written' % n)


if __name__ == '__main__':
    sys.exit(main())

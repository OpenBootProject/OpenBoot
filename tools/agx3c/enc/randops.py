# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Random operand tuples inside the select domains of a table variant (test support for decode(encode(x)) == x)."""
import random
from typing import List, Optional

from . import table as T
from .encode import MAX_REG


def random_operands(v: T.Variant, rng: random.Random) -> Optional[List[str]]:
    """one operand tuple that every field of variant v accepts (registers from the domains, immediates from the mapped bits and the group values); None if the draw fails"""
    out: List[Optional[str]] = [None] * v.nops
    for opi in range(v.nops):
        fs = v.operand_fields(opi)
        gs = v.groups(opi)
        f = fs[0] if fs else None
        if f is None and not gs:
            return None
        if f is None or f.kind == 'imm':
            val = 0
            for g_ in fs:
                for j in g_.map:
                    if rng.random() < 0.35:
                        val |= 1 << j
            for g in gs:
                val = (val & ~g.gmask) | rng.choice(sorted(g.tab))
            W = v.sext.get(opi, 0)
            if W >= 40 and (val >> (W - 1)) & 1:
                val &= (1 << (W - 1)) - 1
            out[opi] = '#%#x' % val
        elif f.kind == 'uexpr':
            nbits = sum(1 << j for j in f.map if j < 10)
            ns = sorted(n for n in f.ns if n & ~nbits == 0)
            if not ns or not f.sizes:
                return None
            out[opi] = 'U%d/%d' % (rng.choice(ns), rng.choice(sorted(f.sizes)))
        elif f.kind == 'table':
            if not f.names:
                return None
            out[opi] = rng.choice(sorted(f.names))
        else:
            k = rng.choice(sorted(f.dom))
            if not f.dom[k]:
                return None
            u = rng.choice(sorted(f.dom[k]))
            if k == 'full':
                out[opi] = 'R%d' % u
            elif k == 'half':
                out[opi] = 'R%d%s' % (u // 2, 'H' if u & 1 else 'L')
            else:
                cnt = int(k[5:])
                if u + cnt - 1 > MAX_REG:
                    return None
                out[opi] = '_'.join('R%d' % (u + i) for i in range(cnt))
            if int(''.join(c for c in out[opi].split('_')[-1] if c.isdigit())) > MAX_REG:
                return None
    return out

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Typed model of the AGX3 bit-layout table, VERSION 2 (data/agx3-encodings.tsv) and of the exact operand tuples (data/agx3-encodings.forms.tsv).

Model of the delivery (its README, summarised in docs/ENCODER.md):
    bytes = BASE xor (xor over the sub-fields of every operand of the mask of every set value bit / feature bit) xor (the table entry of every categorical group / enumerated register)
An id has FORMS (operand-kind pattern, e.g. R I R I U I); a form has LENGTH VARIANTS. The length is not found by trying variants but by NEED: every operand value requires a length
(`oN.need` rows, only on the first variant of a form), the emitted length is the maximum over the operands, and the variant of that length whose need-vector list (`keys=` on its
#base row) contains the operands' need-vector (else the nearest one) supplies the layout. This module only parses; encode.py and decode.py use it. Pure Python 3 stdlib, no Apple code.
"""
import os
import re
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Set, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data')
TSV = os.path.join(DATA, 'agx3-encodings.tsv')
FORMS = os.path.join(DATA, 'agx3-encodings.forms.tsv')
VERIFY = os.path.join(DATA, 'agx3-encodings.verify.tsv')
M64 = (1 << 64) - 1


def parse_ranges(t: str) -> Set[int]:
    out = set()
    for p in t.split(','):
        if p:
            a, _, b = p.partition('-')
            out.update(range(int(a), int(b or a) + 1))
    return out


def mask_of(bits) -> int:
    m = 0
    for b in bits:
        m |= 1 << b
    return m


@dataclass
class Group:
    """categorical group of immediate value bits: (value & gmask) -> xor mask (the table lists the absolute values the variant can encode)"""
    name: str
    opi: int
    gmask: int
    tab: Dict[int, int]
    bits: Set[int]

    @property
    def vals(self):
        return set(self.tab)


@dataclass
class Field:
    name: str
    opi: int
    role: str                 # Rd Ra Rb Rc flags.5_6 mod.4_5 imm.0_7 U Rd_flag ...
    kind: str                 # imm | reg | uexpr | table
    bits: Set[int]
    map: Dict[int, int] = field(default_factory=dict)       # feature bit j -> xor mask (imm: value bit j, reg: feature bit, uexpr: n bit / size bit)
    mask: int = 0             # imm: the value bits this sub-field encodes
    sext: int = 0             # imm: sign-extension width of the OPERAND (from the need row of the form)
    kinds: List[str] = field(default_factory=list)          # reg: full / half / multiK
    hbits: int = 0
    dom: Dict[str, Set[int]] = field(default_factory=dict)  # reg: kind -> u that the table's need rows list for the form (u = h for half, h/2 for full and tuples)
    ns: Set[int] = field(default_factory=set)               # uexpr: uniform numbers the need rows list (all sizes)
    sizes: Set[int] = field(default_factory=set)
    names: Set[str] = field(default_factory=set)            # table (enumerated registers)
    tab: Dict[str, int] = field(default_factory=dict)


class Need:
    """what one operand value requires (the `oN.need` row of a form): need(token, L0) -> (length, '') or (None, reason)"""
    def __init__(self, spec: str):
        self.spec = spec
        self.kind = None
        self.base = 0
        self.sext = 0
        self.bits: Dict[int, Optional[int]] = {}
        self.groups: List[Tuple[int, Dict[int, Optional[int]]]] = []
        self.regs: Dict[Tuple[str, int], Optional[int]] = {}       # (kind, u) -> length (None: refused)
        self.names: Dict[str, Optional[int]] = {}
        self.uni: Dict[Tuple[int, int], Optional[int]] = {}        # (size, n) -> length
        if spec.startswith('base='):
            self.kind = 'imm'
            for part in spec.split(';'):
                k, _, v = part.partition('=')
                if k == 'base':
                    self.base = int(v, 16)
                elif k == 'sext':
                    self.sext = int(v)
                elif k == 'bits':
                    for it in v.split(','):
                        if it:
                            b, _, ln = it.partition(':')
                            self.bits[int(b)] = None if ln == 'x' else int(ln)
                elif k == 'g':
                    gm, _, rest = v.partition('@')
                    tab = {}
                    for it in rest.split('|'):
                        if it:
                            val, _, ln = it.partition(':')
                            tab[int(val, 16)] = None if ln == 'x' else int(ln)
                    self.groups.append((int(gm, 16), tab))
        else:
            for part in spec.split(';'):
                a = part.split(':')
                ln = None if a[0] == 'x' else int(a[0])
                if len(a) == 2:                                            # <length>:<NAME>|<NAME>
                    self.kind = 'name'
                    for n in a[1].split('|'):
                        self.names[n.upper()] = ln
                elif len(a) == 3 and a[1] in ('2', '4', '8'):             # <length>:<size>:<n ranges>
                    self.kind = 'uni'
                    for n in parse_ranges(a[2]):
                        self.uni[(int(a[1]), n)] = ln
                elif len(a) == 3:                                          # <length>:<kind>:<u ranges>
                    self.kind = 'reg'
                    for u in parse_ranges(a[2]):
                        self.regs[(a[1], u)] = ln

    def imm(self, v: int, L0: int):
        W = self.sext                       # sext only says how a sign-extended value (all bits from W up set) is read: its low W bits; other high bits are ordinary value bits
        if W:
            if v >> 63 and (v | ((1 << W) - 1)) == M64:
                v &= (1 << W) - 1
        n = L0
        b = v
        while b:
            j = (b & -b).bit_length() - 1
            b &= b - 1
            if j in self.bits:
                ln = self.bits[j]
                if ln is None:
                    return None, 'immediate bit %d is refused by Apple\'s emitter' % j, v
                n = max(n, ln)
        for gm, tab in self.groups:
            if (v & gm) in tab:
                ln = tab[v & gm]
                if ln is None:
                    return None, 'immediate value bits %#x = %#x refused by Apple\'s emitter' % (gm, v & gm), v
                n = max(n, ln)
        return n, '', v


@dataclass
class Variant:
    id: int
    index: int
    length: int
    base: int = 0
    opmask: int = 0
    opval: int = 0
    keys: List[Tuple[int, ...]] = field(default_factory=list)   # need-vectors served by this variant
    fi: int = 0
    pattern: str = ''                                             # operand kinds of the form: R / I / U per operand
    L0: int = 0
    fields: List[object] = field(default_factory=list)            # Field and Group in file order
    needs: Dict[int, Need] = field(default_factory=dict)          # operand index -> Need (shared with every variant of the form)
    sext: Dict[int, int] = field(default_factory=dict)

    def groups(self, opi: int) -> List[Group]:
        return [g for g in self.fields if isinstance(g, Group) and g.opi == opi]

    def operand_fields(self, opi: int) -> List[Field]:
        return [f for f in self.fields if isinstance(f, Field) and f.opi == opi]

    @property
    def nops(self) -> int:
        return len(self.pattern)


class Table:
    """ids: id -> [Variant] sorted by (form index, length, variant index). forms(op): the variants grouped by form."""

    def __init__(self, path: str = TSV):
        self.ids: Dict[int, List[Variant]] = {}
        self.mnemonic: Dict[int, str] = {}
        self.notes: Dict[Tuple[int, int], str] = {}
        with open(path) as fh:
            lines = fh.read().split('\n')
        hdr = lines[0].split('\t')
        assert hdr[:13] == ['id', 'mnemonic', 'variant', 'length', 'field', 'bits', 'width', 'encoding', 'select', 'value', 'map', 'kind', 'note'], hdr
        raw: Dict[int, Dict[int, Variant]] = {}
        needrows: Dict[Tuple[int, int], Dict[int, Need]] = {}
        for ln in lines[1:]:
            if not ln or ln.startswith('#'):
                continue
            r = ln.split('\t')
            r += [''] * (13 - len(r))
            op, mn, vi, L, fld, bits, _w, _enc, sel, val, mp, kind, note = r[:13]
            if kind == 'gap':
                continue
            op, vi, L = int(op), int(vi), int(L)
            if mn:
                self.mnemonic[op] = mn
            v = raw.setdefault(op, {}).setdefault(vi, Variant(op, vi, L))
            if kind == 'base':
                v.base = int.from_bytes(bytes.fromhex(val), 'little')
                self.notes[(op, vi)] = note
                v.keys = [tuple(255 if x == 'x' else int(x) for x in k.split('.')) for k in sel[5:].split('|') if k]
                nt = dict(p.split('=', 1) for p in note.split(';') if '=' in p)
                v.fi, v.L0 = int(nt['fi']), int(nt['L0'])
                v.pattern = nt['form']
                continue
            if kind == 'opcode':
                v.opmask = mask_of(parse_ranges(bits))
                v.opval = int(val, 16)
                continue
            if kind == 'need':
                needrows.setdefault((op, v.fi), {})[int(fld[1:fld.index('.')])] = Need(sel)
                continue
            v.fields.append(self._field(fld, bits, sel, mp, kind))
        for op, vs in raw.items():
            lst = [vs[k] for k in sorted(vs, key=lambda k: (vs[k].fi, vs[k].length, k))]
            for v in lst:
                v.needs = needrows.get((op, v.fi), {})
                v.sext = {i: n.sext for i, n in v.needs.items() if n.kind == 'imm'}
                for f in v.fields:
                    nd = v.needs.get(f.opi)
                    if isinstance(f, Field):
                        if f.kind == 'imm':
                            f.sext = v.sext.get(f.opi, 0)
                        elif nd is not None and f.kind == 'reg':
                            for (k, u), ln in nd.regs.items():
                                if ln is not None and k in f.kinds:
                                    f.dom.setdefault(k, set()).add(u)
                            for k in f.kinds:
                                f.dom.setdefault(k, set())
                        elif nd is not None and f.kind == 'uexpr':
                            f.ns = {n for (s, n), ln in nd.uni.items() if ln is not None}
                            f.sizes = {s for (s, n), ln in nd.uni.items() if ln is not None}
                        elif nd is not None and f.kind == 'table':
                            f.names = {n for n, ln in nd.names.items() if ln is not None}
            self.ids[op] = lst

    @staticmethod
    def _field(fld, bits, sel, mp, kind):
        opi = int(fld[1:fld.index('.')])
        role = fld[fld.index('.') + 1:]
        bs = parse_ranges(bits)
        if kind.startswith('grp:'):
            tab = {}
            for it in mp.split(';'):
                if it:
                    k, _, t = it.partition(':')
                    tab[int(k, 16)] = int(t, 16)
            return Group(fld, opi, int(kind[4:], 16), tab, bs)
        f = Field(fld, opi, role, kind, bs)
        if kind == 'table':
            for it in mp.split(';'):
                if it:
                    n, _, d = it.partition(':')
                    f.tab[n.upper()] = int(d, 16)
            return f
        for it in mp.split(','):
            if it:
                j, _, ps = it.partition(':')
                f.map[int(j)] = mask_of(int(p) for p in ps.split('+'))
        if kind == 'imm':
            f.mask = mask_of(f.map)
        elif kind == 'uexpr':
            pass
        elif kind.startswith('reg:'):
            _, ks, hb = kind.split(':')
            f.kind = 'reg'
            f.kinds = ks.split(',')
            f.hbits = int(hb)
        else:
            raise ValueError('unknown field kind %r' % kind)
        return f

    def variants(self, op: int) -> List[Variant]:
        return self.ids.get(op, [])

    def forms(self, op: int) -> Dict[int, List[Variant]]:
        out: Dict[int, List[Variant]] = {}
        for v in self.ids.get(op, []):
            out.setdefault(v.fi, []).append(v)
        return out

    def arity(self, op: int) -> int:
        return max(v.nops for v in self.ids[op])


# ---------------------------------------------------------------- operand tokens

def parse_token(t):
    """operand text or int -> ('I', value & M64) | ('U', n, size) | ('R', NAME)   (NAME upper case: R5, R5L, R5H, R4_R5, SR_X, FLAG0)"""
    if isinstance(t, int):
        return ('I', t & M64)
    t = t.strip()
    if t.startswith('#'):
        return ('I', int(t[1:], 0) & M64)
    m = re.fullmatch(r'[uU](\d+)/(\d+)', t)
    if m:
        return ('U', int(m.group(1)), int(m.group(2)))
    return ('R', t.upper())


def canon(o) -> object:
    """parsed operand -> the canonical key used by the forms file and by decode(): int (immediate, unsigned 64 bit) or str"""
    if o[0] == 'I':
        return o[1]
    if o[0] == 'U':
        return 'U%d/%d' % (o[1], o[2])
    return o[1]


def fmt(o) -> str:
    """canonical operand -> text"""
    c = canon(o) if isinstance(o, tuple) else o
    return '#%#x' % c if isinstance(c, int) else c


def load_forms(path: str = FORMS) -> Dict[Tuple[int, tuple], bytes]:
    """(id, canonical operand tuple) -> the bytes Apple's emitter gives for exactly these operands"""
    out = {}
    with open(path) as fh:
        for ln in fh.read().split('\n')[1:]:
            if not ln:
                continue
            i, L, ops, hx = ln.split('\t')
            key = (int(i), tuple(canon(parse_token(t)) for t in ops.split(',')))
            b = bytes.fromhex(hx)
            assert len(b) == int(L), ln
            out[key] = b
    return out


@dataclass
class VerifyRow:
    id: int
    variants: int
    random_pass: int
    random_fail: int
    random_refused: int
    corpus_pass: int
    corpus_total: int
    example: str = ''          # smallest failing example (operands | Apple bytes | table bytes)


def load_verify(path: str = VERIFY) -> Dict[int, VerifyRow]:
    out = {}
    with open(path) as fh:
        for ln in fh.read().split('\n')[1:]:
            if ln:
                c = ln.split('\t')
                a = [int(x) for x in c[:7]]
                out[a[0]] = VerifyRow(*a, example=c[7] if len(c) > 7 else '')
    return out


_T: Optional[Table] = None


def default_table() -> Table:
    global _T
    if _T is None:
        _T = Table()
    return _T

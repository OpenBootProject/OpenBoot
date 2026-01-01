# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""AGX3 instruction decoder from the same table as the encoder (inverse of the model bytes = BASE xor masks xor group tables).

decode(bytes) -> [(id, operands, length)]; operands are canonical text tokens exactly as encode() accepts them ('R5', 'R5L', 'R4_R5', 'U4/4', 'SR_X', 'FLAG0', '#0x10').
Algorithm for one variant: opcode bits must match; y = bytes xor BASE; every categorical item (group table / enumerated register) is chosen among the entries whose
mask agrees with y on the item's exclusive bits (bits no other field touches); the remaining linear features (registers, immediates, uniforms) are solved over GF(2)
(columns = the maps; dependent columns are resolved in favour of registers, then uniforms, then immediates); the candidate is accepted only if re-encoding it with the table
gives the original bytes (and its operands are inside the select domains). Among the accepted candidates the shortest variant wins (ties: id, variant index).
Limits: an alias (two operand tuples with the same bytes) comes back as the first solution found; a sign-extended immediate (sext field: branch displacements) decodes
as negative when its top field bit is set.
"""
import itertools
from collections import Counter, defaultdict
from typing import Dict, List, NamedTuple, Optional, Tuple

from . import table as T
from .encode import encode_variant, Encoder, default_encoder, norm_imm
from .table import M64, Field, Group, Table, Variant


class Decoded(NamedTuple):
    op: int
    operands: List[str]
    length: int
    variant: int
    canonical: bool        # True when encode() (the emitter's selection rule) gives the same bytes; False for a non-canonical (longer) form of the same operands
    source: str = 'table'  # 'forms' (the bytes are a corpus tuple of the forms file) or 'table'


class DecodeError(Exception):
    pass


# every id that m5-design.md names (instruction-selection table, control flow 4.2, S5/S6 rows) and that the table covers
DESIGN_IDS = frozenset([12715, 574, 606, 11082, 11079, 12592, 11756, 11757, 443, 14496, 17880, 15312, 15311, 17166, 16959, 16957, 12300, 12297, 10602, 10605, 12290,
                        1020, 3312, 2212, 3680, 3872, 1294, 2592, 12104, 10225, 14980, 13555, 17333, 706, 14404, 17360, 13237, 14209, 466, 615, 14982, 11169, 11170,
                        602, 603, 597, 598, 599, 595, 478, 482, 14981, 13564, 17342])
_KIND_ORDER = {'reg': 0, 'uexpr': 1, 'imm': 2}


def _basis(cols):
    """GF(2) basis of the columns (in priority order): (pivot -> (vector, combo bitset over column indexes), kernel = combos of dependent columns that xor to 0)"""
    basis, kernel = {}, []
    for idx, (_k, m) in enumerate(cols):
        v, c = m, 1 << idx
        while v:
            p = v.bit_length() - 1
            if p in basis:
                bv, bc = basis[p]
                v ^= bv
                c ^= bc
            else:
                basis[p] = (v, c)
                break
        if not v:
            kernel.append(c)
    return basis, kernel


MAX_KERNEL = 8
MAX_ALIASES = 1500        # alias tuples kept per variant (a bound: a few variants have thousands of equivalent operand tuples)
MAX_TRIES = 30000        # re-encode checks per variant and byte string
SEXT_MIN = 40           # decode shows a value as negative only for the wide fields (branch displacements, 48 bits; 62 bits): a small field's top bit is an ordinary value bit


def _solutions(basis, kernel, y):
    """all column-index bitsets whose masks xor to y (aliases come from dependent columns), lightest first; [] when y is not in the span"""
    c = 0
    while y:
        p = y.bit_length() - 1
        if p not in basis:
            return []
        bv, bc = basis[p]
        y ^= bv
        c ^= bc
    sols = {c}
    for kv in kernel[:MAX_KERNEL]:
        sols |= {s ^ kv for s in sols}
    return sorted(sols, key=lambda s: (bin(s).count('1'), s))


def _reg_names(f: Field, ft: int) -> List[str]:
    """register names of field f whose feature bits agree with the solved feature bits ft on every mapped column. The table's register domain (the registers its need rows list for the
    form) comes first: a column the variant does not map cannot be seen, so all domain registers that differ only there are aliases, lowest first. When every layout bit of the
    field has a column (a complete map) any register decodes exactly: those names (outside the domain) are appended, so bytes with a source register the probing never saw still decode."""
    out = []
    for ki, k in enumerate(f.kinds):
        for u in sorted(f.dom.get(k, ())):
            h = u if k == 'half' else 2 * u
            cand = h | ((1 << (f.hbits + ki - 1)) if ki else 0)
            if all(((cand >> j) & 1) == ((ft >> j) & 1) for j in f.map):
                out.append(_name(k, u))
    nsel = max(len(f.kinds) - 1, 0)
    if all(j in f.map for j in range(1, f.hbits)) and f.hbits:
        h = ft & ((1 << f.hbits) - 1)
        sel = (ft >> f.hbits) & ((1 << nsel) - 1) if nsel else 0
        for ki, k in enumerate(f.kinds):
            if sel != ((1 << (ki - 1)) if ki else 0) or (k != 'half' and h & 1):
                continue
            n = _name(k, h if k == 'half' else h // 2)
            if n not in out:
                out.append(n)
    return out


def _name(k: str, u: int) -> str:
    if k == 'half':
        return 'R%d%s' % (u // 2, 'H' if u & 1 else 'L')
    if k == 'full':
        return 'R%d' % u
    return '_'.join('R%d' % (u + j) for j in range(int(k[5:])))


class Decoder:
    def __init__(self, tab: Optional[Table] = None, enc: Optional[Encoder] = None, mode: str = 'exact-first'):
        self.tab = tab or T.default_table()
        self.enc = enc or default_encoder()
        self.mode = mode
        self.rev: Dict[bytes, List[Tuple[int, List[str]]]] = defaultdict(list)    # bytes -> corpus tuples (forms file)
        for (i, key), b in self.enc.forms.items():
            self.rev[b].append((i, [T.fmt(k) for k in key]))
        self.freq: Counter = Counter()                   # (id, operand index, operand text) -> forms tuples that carry it: ranks aliases (same bytes, other operands)
        for (i, key), b in self.enc.forms.items():
            for n, k in enumerate(key):
                self.freq[(i, n, T.fmt(k))] += 1
        try:                                             # operand values of the 223 hardware-run kernels (the interpreter's reading of them): a second prior for alias ranking
            from .ktab_listing import interp_instructions
            from tools.agx3c.interp import ktab as _kt
            for k in _kt.load():
                for i in interp_instructions(k.code):
                    if '?' not in i.tokens:
                        for n, t in enumerate(i.tokens):
                            self.freq[(i.op, n, t)] += 1
        except Exception:                                # noqa: BLE001  no kernel table: forms-file prior only
            pass
        self.by_len: Dict[int, List[Variant]] = defaultdict(list)
        for op, vs in self.tab.ids.items():
            for v in vs:
                self.by_len[v.length].append(v)
        for L in self.by_len:
            self.by_len[L].sort(key=lambda v: (v.id, v.index))
        self._meta: Dict[Tuple[int, int], tuple] = {}
        self._memo: Dict[Tuple[int, int, bytes], List[List[str]]] = {}

    def _prep(self, v: Variant):
        key = (v.id, v.index)
        if key not in self._meta:
            cover = Counter()
            for f in v.fields:
                for b in f.bits:
                    cover[b] += 1
            cats = []
            for f in v.fields:
                if isinstance(f, Group):
                    ents = [(k, m) for k, m in f.tab.items()]
                elif f.kind == 'table':
                    ents = list(f.tab.items())
                else:
                    continue
                excl = T.mask_of(b for b in f.bits if cover[b] == 1)
                cats.append((f, ents, excl))
            lin = []
            for f in sorted([f for f in v.fields if isinstance(f, Field) and f.kind in _KIND_ORDER], key=lambda f: _KIND_ORDER[f.kind]):
                for j in sorted(f.map):
                    lin.append(((id(f), j), f.map[j]))
            linf = [f for f in v.fields if isinstance(f, Field) and f.kind in _KIND_ORDER]
            basis, kernel = _basis(lin)
            self._meta[key] = (cats, lin, linf, basis, kernel)
        return self._meta[key]

    def decode_variant_all(self, v: Variant, data: bytes) -> List[List[str]]:
        """every operand tuple (aliases included, lightest first) that this variant encodes to exactly `data`"""
        x = int.from_bytes(data, 'little')
        if (x & v.opmask) != v.opval:
            return []
        mk = (v.id, v.index, bytes(data))
        if mk in self._memo:
            return self._memo[mk]
        r = self._decode_variant_all(v, x, data)
        r.sort(key=lambda ops: -sum(self.freq.get((v.id, n, o), 0) for n, o in enumerate(ops)))      # stable: lightest first among equally frequent aliases
        self._memo[mk] = r
        return r

    def _decode_variant_all(self, v: Variant, x: int, data: bytes) -> List[List[str]]:
        y = x ^ v.base
        cats, lin, linf, basis, kernel = self._prep(v)
        choices = []
        for f, ents, excl in cats:
            cand = [(k, m) for k, m in ents if (m & excl) == (y & excl)]
            if not cand:
                return []
            choices.append(cand)
        n = 1
        for c in choices:
            n *= len(c)
        if n > 4096:
            return []
        nops = v.nops
        out = []
        budget = MAX_TRIES
        for combo in itertools.product(*choices):
            if budget <= 0 or len(out) >= MAX_ALIASES:
                break
            y2 = y
            for _k, m in combo:
                y2 ^= m
            for bits in _solutions(basis, kernel, y2):
                sol = {lin[i][0] for i in range(len(lin)) if (bits >> i) & 1}
                for ops in self._build(v, cats, combo, linf, sol, nops) or []:
                    if ops in out:
                        continue
                    budget -= 1
                    if budget <= 0 or len(out) >= MAX_ALIASES:
                        break
                    b, _why = encode_variant(v, [T.parse_token(o) for o in ops])
                    if b == data:
                        out.append(ops)
        return out

    def decode_variant(self, v: Variant, data: bytes) -> Optional[List[str]]:
        r = self.decode_variant_all(v, data)
        return r[0] if r else None

    def _build(self, v, cats, combo, linf, sol, nops) -> Optional[List[List[str]]]:
        out: List[Optional[object]] = [None] * nops
        grp: Dict[int, int] = defaultdict(int)
        imm: Dict[int, int] = defaultdict(int)
        for (f, _ents, _e), (k, _m) in zip(cats, combo):
            if isinstance(f, Group):
                grp[f.opi] |= k
                imm[f.opi] |= 0
            else:
                out[f.opi] = k
        for f in linf:
            ft = 0
            for j in f.map:
                if (id(f), j) in sol:
                    ft |= 1 << j
            if f.kind == 'imm':
                imm[f.opi] |= ft
            elif f.kind == 'uexpr':
                b10, b11 = (ft >> 10) & 1, (ft >> 11) & 1
                if b10 and b11:
                    return None
                size = 8 if b11 else 4 if b10 else 2
                if 10 not in f.map and 11 not in f.map:      # the size is not encoded in this variant: the domain says which one
                    size = min(f.sizes) if f.sizes else size
                out[f.opi] = 'U%d/%d' % (ft & 0x3ff, size)
            else:
                out[f.opi] = _reg_names(f, ft) or None
        seen = self.enc._dropped_seen(v.id)
        for opi, val in imm.items():
            val |= grp.get(opi, 0)
            val |= seen.get((v.index, opi), 0)               # bits no variant encodes but every hardware-run corpus tuple carries (the `0x20000000` of the ctrl word of lddev / stdev)
            W = v.sext.get(opi, 0)
            if W >= SEXT_MIN and (val >> (W - 1)) & 1:
                val |= M64 & ~((1 << W) - 1)
            out[opi] = '#%#x' % (val & M64)
        for i, c in enumerate(v.pattern):                    # an immediate operand that the variant does not encode at all reads as 0
            if out[i] is None and c == 'I':
                out[i] = '#0x0'
        if any(o is None for o in out):
            return None
        res = [[]]
        for o in out:
            res = [r + [x] for r in res for x in (o if isinstance(o, list) else [o])]
        return res

    # ------------------------------------------------------------------ public
    def decode_at(self, data: bytes, off: int = 0, length: Optional[int] = None, ids=None) -> List[Decoded]:
        """all consistent candidates for the instruction at off, best first. length: the instruction length when known (else the shortest length that has a candidate).
        The bytes do not always determine the id (the store / load / atomic families share one layout and differ only in the operand values): ranking = corpus tuple of the
        forms file (exact-first mode), canonical form, id of the compiler's design table, id, variant."""
        res = []
        lens = [length] if length else sorted(self.by_len)
        for L in lens:
            chunk = bytes(data[off:off + L])
            if len(chunk) != L:
                continue
            cand = []
            if self.mode == 'exact-first':
                for i, ops in self.rev.get(chunk, []):
                    if ids is None or i in ids:
                        cand.append((0, i, -1, Decoded(i, list(ops), L, -1, True, 'forms')))
            for v in self.by_len.get(L, []):
                if ids is not None and v.id not in ids:
                    continue
                alts = self.decode_variant_all(v, chunk)
                if not alts:
                    continue
                try:
                    canon = self.enc.encode(v.id, alts[0], 'generic', strict=False, restrict=False).data == chunk
                except Exception:
                    canon = False
                for n, ops in enumerate(alts):
                    cand.append((1 + (not canon) + 0.5 * (v.id not in DESIGN_IDS), v.id, v.index * 1000 + n, Decoded(v.id, ops, L, v.index, canon)))
            cand.sort(key=lambda c: c[:3])
            res += [c[3] for c in cand]
            if res and not length:
                break
        return res

    def decode_one(self, data: bytes, off: int = 0, length: Optional[int] = None, ids=None) -> Decoded:
        r = self.decode_at(data, off, length, ids)
        if not r:
            raise DecodeError('no variant of the table decodes the bytes at offset %d: %s' % (off, bytes(data[off:off + 16]).hex()))
        return r[0]

    def decode(self, data: bytes) -> List[Tuple[int, List[str], int]]:
        data = bytes(data)
        out, off = [], 0
        while off < len(data):
            d = self.decode_one(data, off)
            out.append((d.op, d.operands, d.length))
            off += d.length
        return out


_D: Optional[Decoder] = None


def default_decoder() -> Decoder:
    global _D
    if _D is None:
        _D = Decoder()
    return _D


def decode(data: bytes) -> List[Tuple[int, List[str], int]]:
    return default_decoder().decode(data)


def decode_one(data: bytes, off: int = 0, length: Optional[int] = None) -> Decoded:
    return default_decoder().decode_one(data, off, length)

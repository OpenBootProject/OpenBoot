# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""AGX3 instruction encoder: `encode(id, operands) -> (bytes, confidence)` and `encode_listing(text) -> bytes`, from the bit-layout table (version 2) only.

Model and selection rule: see table.py and docs/ENCODER.md. The encoder REFUSES (Unencodable, with the reason) instead of truncating:
  * an id that is not `table-usable` (verify.tsv shows a random failure or a corpus mismatch) unless the operand tuple is in the forms file (class `exact`),
  * an operand outside the table's need domains (a source register the probing never saw, an immediate bit that Apple's emitter refuses),
  * an immediate with bits that the selected variant does not encode (they would be dropped silently),
  * a register outside R0..R125 (hardware limit; the table accepts up to R143), a register tuple that is not consecutive, a wrong operand count.
Confidence classes: `exact` (the forms file's bytes: Apple's own output for exactly these operands) and `single-operand-proven` = the id is `table-usable` (random_fail = 0 and corpus_pass =
corpus_total in verify.tsv; the class name is the version-1 one, kept for the back end's report tests). Research mode (restrict=False) also answers the other ids from the table, class `unverified-combination`.
"""
import re
from typing import Dict, List, NamedTuple, Optional, Sequence, Tuple

from . import table as T
from .table import M64, Field, Group, Table, Variant

EXACT = 'exact'
# class names are kept from version 1 (tests/test_s1_encoder.py and test_s4_encoder.py of the back end check them); under version 2 `single-operand-proven` means: the id is table-usable
USABLE = 'single-operand-proven'
UNVERIFIED = 'unverified-combination'
RANK = {UNVERIFIED: 0, USABLE: 1, EXACT: 2}
MAX_REG = 125                     # hardware limit R0..R125 (notes #1214); the table accepts up to R143
GENERIC, EXACT_FIRST = 'generic', 'exact-first'


class Unencodable(Exception):
    def __init__(self, reason, op=None, operands=None):
        Exception.__init__(self, ('op%s: ' % op if op is not None else '') + reason)
        self.reason, self.op, self.operands = reason, op, operands


class Enc(tuple):
    """(bytes, confidence); attributes: variant (table variant index, None when the bytes came from the forms file), length, source ('forms' | 'table')"""
    def __new__(cls, data, confidence, variant=None, source='table'):
        o = tuple.__new__(cls, (data, confidence))
        o.variant, o.length, o.source = variant, len(data), source
        return o

    @property
    def data(self):
        return self[0]

    @property
    def confidence(self):
        return self[1]


_REG = re.compile(r'R(\d+)([LH]?)$')
_TUP = re.compile(r'R(\d+)((?:_R\d+)+)$')


def reg_feature(f: Field, name: str):
    """register name -> (feature bits, kind, u) for field f, or None when the register class of f does not accept it"""
    m = _REG.match(name)
    if m:
        k = 'half' if m.group(2) else 'full'
        h = 2 * int(m.group(1)) + (m.group(2) == 'H')
    else:
        m = _TUP.match(name)
        if not m:
            return None
        k = 'multi%d' % len(m.group(2).split('_'))
        h = 2 * int(m.group(1))
    if k not in f.kinds:
        return None
    ft = h
    ki = f.kinds.index(k)
    if ki:
        ft |= 1 << (f.hbits + ki - 1)
    return ft, k, (h if k == 'half' else h // 2)


def check_register_limit(name: str):
    """-> reason or None for a register token"""
    m = _REG.match(name)
    if m:
        return None if int(m.group(1)) <= MAX_REG else '%s is outside R0..R%d (hardware limit; the table would accept up to R143)' % (name, MAX_REG)
    m = _TUP.match(name)
    if m:
        regs = [int(m.group(1))] + [int(x) for x in m.group(2)[2:].split('_R')]
        if any(b != a + 1 for a, b in zip(regs, regs[1:])):
            return '%s: register tuple must be consecutive registers' % name
        if regs[-1] > MAX_REG:
            return '%s is outside R0..R%d (hardware limit)' % (name, MAX_REG)
    return None


def xor_of_map(mp: Dict[int, int], ft: int) -> int:
    x = 0
    for j, mk in mp.items():
        if (ft >> j) & 1:
            x ^= mk
    return x


def norm_imm(v: Variant, opi: int, val: int) -> int:
    """the immediate as the emitter sees it: a value whose bits from the field width W upward are all set is sign-extended -> its low W bits (branch displacements)"""
    W = v.sext.get(opi, 0)
    if W and val >> 63 and (val | ((1 << W) - 1)) == M64:
        return val & ((1 << W) - 1)
    return val


def contrib(v: Variant, f, o) -> Tuple[Optional[int], str]:
    """-> (xor mask, '') of operand o in field f, or (None, reason) when the variant cannot encode o in this field"""
    if isinstance(f, Group):
        if o[0] != 'I':
            return None, '%s expects an immediate' % f.name
        key = norm_imm(v, f.opi, o[1]) & f.gmask
        c = f.tab.get(key)
        return (c, '') if c is not None else (None, '%s: value bits %#x are not encodable by this variant' % (f.name, key))
    if f.kind == 'table':
        if o[0] != 'R' or o[1] not in f.tab:
            return None, '%s expects one of the enumerated registers (%s), got %s' % (f.name, ','.join(sorted(f.tab))[:60], o[1] if o[0] == 'R' else o)
        return f.tab[o[1]], ''
    if f.kind == 'imm':
        if o[0] != 'I':
            return None, '%s expects an immediate' % f.name
        return xor_of_map(f.map, norm_imm(v, f.opi, o[1])), ''
    if f.kind == 'uexpr':
        if o[0] != 'U':
            return None, '%s expects U<n>/<size>' % f.name
        nbits = 0
        for j in f.map:
            if j < 10:
                nbits |= 1 << j
        if o[1] & ~nbits:
            return None, '%s: U%d does not fit the %d-bit uniform number of this variant' % (f.name, o[1], bin(nbits).count('1'))
        sizebits = (o[2] == 4) << 10 | (o[2] == 8) << 11
        return xor_of_map(f.map, o[1] | sizebits), ''
    if o[0] != 'R':
        return None, '%s expects a register' % f.name
    r = reg_feature(f, o[1])
    if r is None:
        return None, '%s: register %s is not of the class(es) %s' % (f.name, o[1], '/'.join(f.kinds))
    ft, k, u = r
    return xor_of_map(f.map, ft), ''


def dropped_bits(v: Variant, ops) -> Dict[int, int]:
    """operand index -> immediate bits (after the sign-extension rule) that the variant does not encode (neither mapped nor in a group): the emitter ignores them"""
    mapped: Dict[int, int] = {}
    for f in v.fields:
        if isinstance(f, Field) and f.kind == 'imm':
            mapped[f.opi] = mapped.get(f.opi, 0) | f.mask
        elif isinstance(f, Group):
            mapped[f.opi] = mapped.get(f.opi, 0) | f.gmask
    out = {}
    for opi, o in enumerate(ops):
        if o[0] == 'I' and opi in mapped:
            d = norm_imm(v, opi, o[1]) & ~mapped[opi] & M64
            if d:
                out[opi] = d
    return out


def encode_variant(v: Variant, ops) -> Tuple[Optional[bytes], str]:
    x = v.base
    for f in v.fields:
        if f.opi >= len(ops):
            return None, 'too few operands'
        c, why = contrib(v, f, ops[f.opi])
        if c is None:
            return None, why
        x ^= c
    return x.to_bytes(v.length, 'little'), ''


def pattern_of(ops) -> str:
    return ''.join('I' if o[0] == 'I' else 'U' if o[0] == 'U' else 'R' for o in ops)


def operand_needs(v: Variant, ops) -> Tuple[Optional[List[int]], str]:
    """the length every operand value requires in the form of v -> (needs, '') or (None, reason: refused by Apple's emitter / outside the table's domain)"""
    needs = []
    for i, o in enumerate(ops):
        nd = v.needs.get(i)
        if nd is None:
            return None, 'form has no need row for operand %d' % i
        if o[0] == 'I':
            if nd.kind != 'imm':
                return None, 'operand %d is not an immediate here' % i
            n, why, _ = nd.imm(o[1], v.L0)
            if n is None:
                return None, 'operand %d: %s' % (i, why)
        elif o[0] == 'U':
            n = nd.uni.get((o[2], o[1])) if nd.kind == 'uni' else None
            if n is None:
                return None, 'operand %d: U%d/%d is outside the table (no length known)' % (i, o[1], o[2])
        else:
            name = o[1]
            if nd.kind == 'name':
                n = nd.names.get(name)
                if n is None:
                    return None, 'operand %d: %s is not in the enumerated registers of the table' % (i, name)
            elif nd.kind == 'reg':
                m = _REG.match(name)
                if m:
                    k = 'half' if m.group(2) else 'full'
                    h = 2 * int(m.group(1)) + (m.group(2) == 'H')
                else:
                    m = _TUP.match(name)
                    if not m:
                        return None, 'operand %d: %s is not a register name' % (i, name)
                    k = 'multi%d' % len(m.group(2).split('_'))
                    h = 2 * int(m.group(1))
                u = h if k == 'half' else h // 2
                n = nd.regs.get((k, u))
                if n is None:
                    return None, 'operand %d: register %s is outside the source/destination domain of the table for this form (no length known)' % (i, name)
            else:
                return None, 'operand %d: a register where the form has another operand kind' % i
        needs.append(n)
    return needs, ''


def _hamming(a, b):
    return sum(x != y for x, y in zip(a, b))


class Ctx:
    """per-encode observations (kept for API symmetry)"""
    def __init__(self):
        self.used: List[str] = []


class Encoder:
    def __init__(self, tab: Optional[Table] = None, forms=None, verify=None):
        self.tab = tab or T.default_table()
        self.forms = T.load_forms() if forms is None else forms
        self.verify = T.load_verify() if verify is None else verify
        self.forms_by_id: Dict[int, list] = {}
        for (i, key), b in self.forms.items():
            self.forms_by_id.setdefault(i, []).append((key, b))
        self._seen_dropped: Dict[int, Dict[Tuple[int, int], int]] = {}

    def table_usable(self, op: int) -> bool:
        """zero mismatches in the delivery's check: random_fail = 0 and corpus_pass = corpus_total"""
        vr = self.verify.get(op)
        return vr is not None and vr.random_fail == 0 and vr.corpus_pass == vr.corpus_total

    # ------------------------------------------------------------------ core (table only)
    def _parse(self, op: int, operands: Sequence):
        if op not in self.tab.ids:
            raise Unencodable('id %s is not in the table' % op, op)
        ops = [T.parse_token(t) for t in operands]
        n = self.tab.arity(op)
        if len(ops) != n:
            raise Unencodable('expects %d operands, got %d' % (n, len(ops)), op, operands)
        for o in ops:
            if o[0] == 'R':
                why = check_register_limit(o[1])
                if why:
                    raise Unencodable(why, op, operands)
        return ops

    def select(self, op: int, ops, length: Optional[int] = None, min_length: int = 0, ctx=None) -> Tuple[bytes, Variant]:
        """the delivery's rule: per form whose operand-kind pattern matches, need of every operand -> L = max (>= min_length); the variant of length L (or the forced length) whose
        key list holds the need vector, else the nearest key -> (bytes, variant). Unencodable when no form / variant takes the operands."""
        pat = pattern_of(ops)
        why_all = []
        for fi, vs in self.tab.forms(op).items():
            if vs[0].pattern != pat:
                continue
            needs, why = operand_needs(vs[0], ops)
            if needs is None:
                why_all.append('form %d (%s): %s' % (fi, vs[0].pattern, why))
                continue
            L = max(max(needs), min_length, vs[0].L0)
            if length:
                if length < max(needs):
                    why_all.append('form %d: the operands require %d bytes, %d forced' % (fi, max(needs), length))
                    continue
                L = length
            cands = [v for v in vs if v.length == L]
            if not cands:
                why_all.append('form %d: no variant of length %d' % (fi, L))
                continue
            key = tuple(needs)
            order = sorted(cands, key=lambda v: (min([_hamming(key, k) for k in v.keys] or [99]), v.index))
            for v in order:
                b, why = encode_variant(v, ops)
                if b is not None:
                    return b, v
                why_all.append('variant %d (%d B): %s' % (v.index, v.length, why))
        if not why_all:
            raise Unencodable('no form of the table has the operand-kind pattern %s' % pat, op, ops)
        seen, short = set(), []
        for w in why_all:
            k = w.split(': ', 1)[-1]
            if k not in seen:
                seen.add(k)
                short.append(w)
        raise Unencodable('no variant accepts the operands: ' + ' | '.join(short[:4]) + (' | ...' if len(short) > 4 else ''), op, ops)

    def generic(self, op: int, ops, length: Optional[int] = None, strict: bool = True, min_length: int = 0, ctx=None) -> Tuple[bytes, int]:
        """table-only encoding of parsed operands -> (bytes, variant index).
        strict: immediate bits that the selected variant does not encode are refused unless the corpus carries exactly those bits in that operand of that variant (then they are
        known don't-care bits of the emitter: seen in hardware-proven tuples that the table reproduces)."""
        b, v = self.select(op, ops, length, min_length, ctx)
        if strict:
            allowed = self._dropped_seen(op)
            for opi, d in dropped_bits(v, ops).items():
                extra = d & ~allowed.get((v.index, opi), 0)
                if extra:
                    raise Unencodable('refused instead of truncating: operand %d: immediate %#x has bits %#x that the selected %d-byte variant %d does not encode '
                                      '(the emitter would drop them silently; no corpus tuple carries them there)' % (opi, ops[opi][1], extra, v.length, v.index), op, ops)
        return b, v.index

    def _dropped_seen(self, op: int) -> Dict[Tuple[int, int], int]:
        """(variant index, operand index) -> union of the dropped immediate bits of the forms tuples that the table reproduces byte-exactly (don't-care bits of the emitter)"""
        if op not in self._seen_dropped:
            out: Dict[Tuple[int, int], int] = {}
            for key, b in self.forms_by_id.get(op, []):
                ops = [T.parse_token(x) for x in key]
                try:
                    g, v = self.select(op, ops, length=len(b))
                except Unencodable:
                    continue
                if g == b:
                    for opi, d in dropped_bits(v, ops).items():
                        out[(v.index, opi)] = out.get((v.index, opi), 0) | d
            self._seen_dropped[op] = out
        return self._seen_dropped[op]

    # ------------------------------------------------------------------ public
    def encode(self, op: int, operands: Sequence, mode: str = EXACT_FIRST, length: Optional[int] = None, strict: bool = True, min_length: int = 0,
               restrict: bool = True) -> Enc:
        """-> Enc (bytes, confidence). mode 'exact-first': the forms file when the operand tuple is in it (and `length` agrees), else the table; mode 'generic': table only.
        restrict=True (default): the table answers only for `table-usable` ids (zero mismatches in verify.tsv); any other id raises Unencodable('id not table-usable') unless
        the tuple is in the forms file. restrict=False (research / the delivery's own numbers): every id from the table, class `unverified` for the non-usable ones.
        length: force the byte length (the corpus holds non-canonical longer forms). strict=False lets the emitter's silent dropping of unencoded immediate bits pass."""
        ops = self._parse(op, operands)
        key = tuple(T.canon(o) for o in ops)
        if mode not in (GENERIC, EXACT_FIRST):
            raise ValueError('mode must be generic or exact-first')
        fb = self.forms.get((op, key))
        if mode == EXACT_FIRST and fb is not None and (not length or length == len(fb)) and len(fb) >= min_length:
            return Enc(fb, EXACT, None, 'forms')
        usable = self.table_usable(op)
        if restrict and not usable:
            raise Unencodable('id not table-usable (verify.tsv: %s)' % self._why_not_usable(op), op, operands)
        data, vi = self.generic(op, ops, length=length, strict=strict, min_length=min_length)
        if fb is not None and fb == data:
            return Enc(data, EXACT, vi, 'table')
        return Enc(data, USABLE if usable else UNVERIFIED, vi, 'table')

    def _why_not_usable(self, op: int) -> str:
        vr = self.verify.get(op)
        if vr is None:
            return 'id has no verify row'
        return 'random_fail=%d, corpus_pass=%d of %d' % (vr.random_fail, vr.corpus_pass, vr.corpus_total)


_E: Optional[Encoder] = None


def default_encoder() -> Encoder:
    global _E
    if _E is None:
        _E = Encoder()
    return _E


def encode(op: int, operands: Sequence, mode: str = EXACT_FIRST, length: Optional[int] = None, strict: bool = True, restrict: bool = True) -> Enc:
    return default_encoder().encode(op, operands, mode, length, strict, 0, restrict)


# ---------------------------------------------------------------------- listings

class Item(NamedTuple):
    offset: int
    op: int
    operands: tuple
    data: bytes
    confidence: str
    line: str


_LABEL = re.compile(r'^([A-Za-z_.$][\w.$]*):$')


def parse_listing(text) -> Tuple[List[Tuple[int, List[str], str, Optional[int]]], Dict[str, int]]:
    """-> ([(op, operand tokens, source line, forced length or None)], {label: instruction index}). Accepts `opNNNNN a, b, ...` (operands may be `@Label`), `Label:` lines,
    `;` comments and the assembler's friendly lines of interp/textasm.py (rld / lddev.14 / stdev.10 / ldimm / iadd32 / imadd32 / nop / end).
    Extension: `opNNNNN.L a, b` forces the byte length L (the corpus holds non-canonical longer forms, e.g. 8-byte ldimm of a small value)."""
    if isinstance(text, str):
        text = text.splitlines()
    prog, labels = [], {}
    for raw in text:
        ln = raw.split(';')[0].strip()
        if not ln:
            continue
        m = _LABEL.match(ln)
        if m:
            labels[m.group(1)] = len(prog)
            continue
        mm = re.match(r'op(\d+)(?:\.(\d+))?\b\s*(.*)$', ln)
        if mm:
            rest = mm.group(3).strip()
            toks = [t.strip() for t in rest.split(',')] if rest else []
            if any(not t for t in toks):
                raise Unencodable('empty operand in %r' % ln)
            prog.append((int(mm.group(1)), toks, ln, int(mm.group(2)) if mm.group(2) else None))
            continue
        from tools.agx3c.interp import textasm
        from tools.agx3c.interp.insn import fmt_operand
        ins = textasm.friendly(ln)
        if ins is None:
            raise Unencodable('cannot parse listing line %r' % ln)
        prog.append((ins.op, [fmt_operand(o) for o in ins.ops], ln, None))
    return prog, labels


def encode_listing_ex(text, mode: str = EXACT_FIRST, strict: bool = True, require: Optional[str] = None, enc: Optional[Encoder] = None,
                      restrict: bool = True) -> Tuple[bytes, List[Item]]:
    """whole listing -> (bytes, [Item]). Branch displacements: an operand `@Label` becomes (byte offset of the label - byte offset of the START of this instruction), signed;
    lengths are iterated to a fixed point (an instruction never gets shorter than in the previous round, so the iteration terminates).
    require: minimum confidence ('exact' | 'single-operand-proven'); a lower one raises Unencodable."""
    enc = enc or default_encoder()
    prog, labels = parse_listing(text)
    for op, toks, ln, _L in prog:
        for t in toks:
            if t.startswith('@') and t[1:] not in labels:
                raise Unencodable('undefined label %s in %r' % (t, ln), op)
    n = len(prog)
    lens = [0] * n
    res = [None] * n
    for it in range(64):
        offs, o = [], 0
        for i in range(n):
            offs.append(o)
            o += lens[i] or 2
        # offsets of instructions not yet encoded use the previous lengths (initially 2); label offset = offset of the instruction index
        label_off = {k: (offs[i] if i < n else (offs[-1] + (lens[-1] or 2) if n else 0)) for k, i in labels.items()}
        new = []
        for i, (op, toks, ln, forced) in enumerate(prog):
            ops = []
            for t in toks:
                ops.append((label_off[t[1:]] - offs[i]) if t.startswith('@') else t)
            try:
                new.append(enc.encode(op, ops, mode, length=forced, strict=strict, min_length=0 if forced else lens[i], restrict=restrict))
            except Unencodable as e:
                raise Unencodable('%s (line %r)' % (e.reason, ln), op, ops)
        nl = [len(e.data) for e in new]
        res = new
        if nl == lens:
            break
        lens = nl
    else:
        raise Unencodable('branch displacements did not reach a fixed point')
    out, items, o = bytearray(), [], 0
    for (op, toks, ln, _L), e in zip(prog, res):
        if require and RANK[e.confidence] < RANK[require]:
            raise Unencodable('confidence %s is below the required %s (line %r)' % (e.confidence, require, ln), op, toks)
        items.append(Item(o, op, tuple(toks), e.data, e.confidence, ln))
        out += e.data
        o += len(e.data)
    return bytes(out), items


def encode_listing(text, mode: str = EXACT_FIRST, strict: bool = True, require: Optional[str] = None, restrict: bool = True) -> bytes:
    return encode_listing_ex(text, mode, strict, require, None, restrict)[0]

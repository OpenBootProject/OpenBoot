# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Helpers shared by the tests and the status script: the hardware kernel table (win/gpu/agxkmd/core/agx_ktab_data.h) as listings.

Two sources of operand text for the same bytes:
  * `interp`: the exemplar operands of the interpreter's learned decoder (generator text aligned with the bytes; may hold `?` for operands it could not fit);
  * `own`: operands from enc/decode.py (bytes -> table; no `?`).
Branches (478 / 482, operand 1) become `@L<byte offset of the target>` with a label line, so the listing is what the compiler would emit.
"""
from typing import List, NamedTuple

JUMPS = (478, 482)
M64 = (1 << 64) - 1


class Ins(NamedTuple):
    offset: int
    length: int
    op: int
    tokens: List[str]
    raw: bytes


def interp_instructions(code: bytes) -> List[Ins]:
    from tools.agx3c.interp import decoder
    from tools.agx3c.interp.insn import fmt_operand
    return [Ins(i.offset, i.length, i.op, [fmt_operand(o) for o in i.ops], i.raw) for i in decoder.decode(code)]


def own_instructions(code: bytes, decoder=None) -> List[Ins]:
    """decode with enc/decode.py, using the lengths of the interpreter's decoder for the instruction boundaries (the boundaries are not in question here)"""
    from tools.agx3c.interp import decoder as idec
    from .decode import default_decoder
    d = decoder or default_decoder()
    out = []
    for i in idec.decode(code):
        x = d.decode_one(i.raw, 0, i.length)
        out.append(Ins(i.offset, i.length, x.op, list(x.operands), i.raw))
    return out


def listing_lines(ins: List[Ins], length_hints: bool = False, strict: bool = True, mode: str = 'exact-first') -> List[str]:
    """-> lines with labels; jump displacements (byte units, signed from the START of the jump) turned into labels"""
    starts = {i.offset for i in ins}
    end = ins[-1].offset + ins[-1].length
    targets = {}
    for i in ins:
        if i.op in JUMPS and len(i.tokens) > 1 and i.tokens[1].startswith('#'):
            v = int(i.tokens[1][1:], 0)
            if v >> 63:
                v -= 1 << 64
            t = i.offset + v
            if t in starts or t == end:
                targets[t] = 'L%d' % t
    lines = []
    for i in ins:
        if i.offset in targets:
            lines.append('%s:' % targets[i.offset])
        toks = list(i.tokens)
        if i.op in JUMPS and len(toks) > 1 and toks[1].startswith('#'):
            v = int(toks[1][1:], 0)
            if v >> 63:
                v -= 1 << 64
            if i.offset + v in targets:
                toks[1] = '@' + targets[i.offset + v]
        suffix = ''
        if length_hints and not any(t.startswith('@') for t in toks):
            from .encode import default_encoder, Unencodable
            try:
                natural = default_encoder().encode(i.op, toks, mode, strict=strict, restrict=False).length
            except Unencodable:
                natural = i.length
            if natural != i.length:
                suffix = '.%d' % i.length
        lines.append('op%d%s %s' % (i.op, suffix, ', '.join(toks)))
    if end in targets:
        lines.append('%s:' % targets[end])
    return lines


def kernel_listing(k, source: str = 'interp', length_hints: bool = False, decoder=None, strict: bool = True, mode: str = 'exact-first') -> List[str]:
    ins = interp_instructions(k.code) if source == 'interp' else own_instructions(k.code, decoder)
    return listing_lines(ins, length_hints, strict, mode)


def insns_from_decode(code: bytes, decoder=None):
    """bytes -> [interp Insn] through enc/decode.py (the bytes path of the interpreter run). Stream decode: no lengths from the interpreter's decoder."""
    from tools.agx3c.interp.insn import Insn, parse_operand
    from .decode import default_decoder
    d = decoder or default_decoder()
    out, off = [], 0
    while off < len(code):
        x = d.decode_one(code, off)
        out.append(Insn(x.op, [parse_operand(t) for t in x.operands], x.length, off, bytes(code[off:off + x.length])))
        off += x.length
        if x.op == 706:
            break
    return out

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Measurements over the hardware kernel table (win/gpu/agxkmd/core/agx_ktab_data.h): used by tests/test_enc_ktab.py and by `python3 -m tools.agx3c.enc.report`.

reencode(): every instruction of the 223 kernels, operands = the interpreter's exemplar text of those bytes (ktab_listing.interp_instructions), re-encoded in a mode;
  counts per id: exact (bytes equal with the natural length), with_length (equal when the length of the original is forced), refused (Unencodable), bad (encodes, bytes differ).
kernels(): whole-kernel byte-exactness of encode_listing(listing) for a listing source.
"""
import collections
import sys
from typing import Dict

from . import ktab_listing as KL
from .encode import Unencodable, default_encoder, encode_listing_ex


def _kernels():
    from tools.agx3c.interp import ktab
    return ktab.load()


def reencode(mode: str = 'exact-first', strict: bool = True, source: str = 'interp', restrict: bool = True) -> Dict[int, collections.Counter]:
    enc = default_encoder()
    per: Dict[int, collections.Counter] = collections.defaultdict(collections.Counter)
    for k in _kernels():
        ins = KL.interp_instructions(k.code) if source == 'interp' else KL.own_instructions(k.code)
        for i in ins:
            c = per[i.op]
            c['total'] += 1
            try:
                r = enc.encode(i.op, i.tokens, mode, strict=strict, restrict=restrict)
            except Unencodable:
                c['refused'] += 1
                continue
            if r.data == i.raw:
                c['exact'] += 1
                continue
            try:
                r2 = enc.encode(i.op, i.tokens, mode, length=i.length, strict=strict, restrict=restrict)
            except Unencodable:
                c['bad'] += 1
                continue
            if r2.data != i.raw:
                c['bad'] += 1
                continue
            c['with_length'] += 1
            # why does the natural length differ: the forms file (Apple's emitter) gives the original bytes -> the table's selection is wrong (the lddev-type gap);
            # it gives the table's shorter bytes -> the corpus holds a non-canonical longer form
            from . import table as T
            fb = enc.forms.get((i.op, tuple(T.canon(T.parse_token(t)) for t in i.tokens)))
            c['with_length_selection_gap' if fb == i.raw else 'with_length_noncanonical' if fb == r.data else 'with_length_unknown'] += 1
    return per


def totals(per) -> collections.Counter:
    t = collections.Counter()
    for c in per.values():
        t.update(c)
    return t


def kernels(source: str = 'interp', length_hints: bool = False, mode: str = 'exact-first', strict: bool = True, decoder=None, restrict: bool = True):
    """-> (n exact, [(kernel name, reason or first differing instruction)])"""
    ok, rest = 0, []
    from .decode import DecodeError
    for k in _kernels():
        try:
            b, items = encode_listing_ex(KL.kernel_listing(k, source, length_hints, decoder, strict, mode), mode, strict, restrict=restrict)
        except DecodeError as e:
            rest.append((k.name, 'undecodable: %s' % str(e)[:100]))
            continue
        except Unencodable as e:
            rest.append((k.name, 'refused: %s' % str(e)[:160]))
            continue
        if b == k.code:
            ok += 1
            continue
        ins = KL.interp_instructions(k.code)
        j = next((n for n, (a, x) in enumerate(zip(items, ins)) if a.data != x.raw), None)
        if j is None:
            rest.append((k.name, 'lengths differ: %d vs %d bytes' % (len(b), len(k.code))))
        else:
            rest.append((k.name, 'instruction %d @%d op%d: %s -> %s, original %s' % (j, ins[j].offset, ins[j].op, ', '.join(ins[j].tokens), items[j].data.hex(), ins[j].raw.hex())))
    return ok, rest


def main():
    for mode, strict, restrict in (('generic', False, False), ('generic', True, False), ('exact-first', True, False), ('generic', True, True), ('exact-first', True, True)):
        t = totals(reencode(mode, strict, restrict=restrict))
        print('re-encode %-11s strict=%-5s restrict(table-usable only)=%-5s: total %d exact %d with_length %d (selection gap %d, non-canonical %d, unknown %d) refused %d bad %d' % (
            mode, strict, restrict, t['total'], t['exact'], t['with_length'], t['with_length_selection_gap'], t['with_length_noncanonical'], t['with_length_unknown'], t['refused'], t['bad']))
    for src in ('interp', 'own'):
        for hints in (False, True):
            n, rest = kernels(src, hints)
            print('whole kernels, listing from %-6s length hints=%-5s: %d of 223 byte-exact' % (src, hints, n))
            for r in rest[:5]:
                print('    ', r)


if __name__ == '__main__':
    sys.exit(main())


def decoder_crosscheck(mode: str = 'exact-first'):
    """enc/decode.py against the interpreter's learned decoder on the kernel table (instruction boundaries and lengths from the interpreter's decoder).
    -> Counter: same (id and operands equal), interp_unknown (the interpreter holds a `?` operand), id_differs / ops_differ split by the bytes -> re-encode verdict:
       interp_reencodes (the interpreter's operands also encode to the bytes: an alias, both right), interp_does_not_reencode (they do not: the bytes decide for mine),
       mine_wrong (mine does not re-encode through its variant: must be 0), plus examples"""
    from .decode import Decoder
    from .encode import Unencodable, encode_variant
    from . import table as T
    enc = default_encoder()
    d = Decoder(mode=mode)
    c = collections.Counter()
    ex = collections.defaultdict(list)
    for k in _kernels():
        for i in KL.interp_instructions(k.code):
            r = d.decode_at(i.raw, 0, i.length)
            if not r:
                c['mine_undecodable'] += 1
                ex['mine_undecodable'].append((k.name, i.op, i.raw.hex()))
                continue
            m = r[0]
            # mine must re-encode to the bytes through the very variant it was decoded from (forms hits are Apple's own bytes)
            if m.source == 'table':
                v = next(x for x in enc.tab.ids[m.op] if x.index == m.variant)
                if encode_variant(v, [T.parse_token(t) for t in m.operands])[0] != i.raw:
                    c['mine_wrong'] += 1
            if m.op == i.op and m.operands == i.tokens:
                c['same'] += 1
                continue
            if '?' in i.tokens:
                c['interp_unknown'] += 1
                continue
            kind = 'id_differs' if m.op != i.op else 'ops_differ'
            try:
                ok_i = enc.encode(i.op, i.tokens, 'generic', length=i.length, strict=False, restrict=False).data == i.raw
            except Unencodable:
                ok_i = False
            c['%s_interp_reencodes' % kind if ok_i else '%s_interp_does_not_reencode' % kind] += 1
            ex[kind + ('_interp_reencodes' if ok_i else '_interp_does_not_reencode')].append((k.name, i.op, i.tokens, m.op, m.operands, i.raw.hex()))
    return c, ex


def interp_two_paths(max_steps: int = 3000, restrict: bool = False):
    """run every kernel on the interpreter twice: (text) the own-decoder listing through interp/textasm.py (jump displacements in instruction units),
    (bytes) encode_listing -> bytes -> enc/decode.py stream decode -> Insn list with byte offsets. -> {kernel name: (text result, bytes result)},
    result = ('ok', output words, hardware verdict n_wrong) or ('exc', exception class, op)"""
    from tools.agx3c.interp import machine, runner, textasm
    machine.MAX_STEPS, old = max_steps, machine.MAX_STEPS
    try:
        out = {}
        for k in _kernels():
            lines = KL.kernel_listing(k, 'own')
            res = []
            for path in ('text', 'bytes'):
                try:
                    if path == 'text':
                        prog = textasm.load(lines)
                    else:
                        prog = KL.insns_from_decode(encode_listing_ex(KL.kernel_listing(k, 'own', True), restrict=restrict)[0])
                    _m, words = runner.run_kernel(k, prog=prog)
                    res.append(('ok', tuple(words), runner.compare(k, words)[0]))
                except Exception as e:           # noqa: BLE001  the interpreter's Unsupported / Hang / Undefined are all compared by class
                    res.append(('exc', type(e).__name__, getattr(e, 'op', None)))
            out[k.name] = tuple(res)
        return out
    finally:
        machine.MAX_STEPS = old

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Own encoder against the black box, instruction by instruction.

Classes (every instruction gets one):
  same        the own encoder (exact-first, strict, table-usable ids only) gives the black box's bytes
  own-refuses the own encoder raises Unencodable (reason kept); the black box encoded the instruction, so this is a gap of the table (or a deliberate restriction)
  DIFFERENT   the own encoder gave other bytes with confidence exact or table-usable: a TABLE ERROR (or an operand that the black box reads differently)
Sources: every hand-over listing (operands of the compiler's listing, label operands = the byte displacement the tool was given) and the 223 hardware-kernel table (operands = the black
box's own `dis` of the real bytes, black-box bytes = the tool's assembly of that line, one by one).
"""
import collections
import os
import re
from typing import Dict, List, NamedTuple, Optional

from . import blackbox as B
from . import kernelbytes as observation


class Row(NamedTuple):
    kernel: str
    index: int
    op: int
    operands: str
    bb_hex: str
    own: str                 # own bytes (hex) or the refusal reason
    cls: str
    confidence: str = ''


def classify(op: int, tokens: List[str], bb: bytes, enc=None, mode: str = 'exact-first', restrict: bool = True) -> tuple:
    from tools.agx3c.enc import encode as E
    enc = enc or E.default_encoder()
    try:
        r = enc.encode(op, tokens, mode, strict=True, restrict=restrict)
    except E.Unencodable as e:
        return 'own-refuses', e.reason, ''
    except Exception as e:                     # noqa: BLE001  an operand the encoder cannot even parse is a refusal too
        return 'own-refuses', 'error: %s' % e, ''
    return ('same' if r.data == bb else 'DIFFERENT'), r.data.hex(), r.confidence


def resolve_tokens(listing: str, a: B.Assembled):
    """-> [(op, tokens with every @Label replaced by the displacement given to the tool)]"""
    tp, _ = B.parse(a.tool_text)
    return [(ln.op, ln.tokens) for ln in tp]


def handover_rows_for(path: str, enc=None) -> List[Row]:
    """rows of any listing file (the pipeline's output directory included)"""
    return handover_rows(path, enc, name=os.path.basename(path)[:-len('.agx3s')])


def handover_rows(path: str, enc=None, name: str = None) -> List[Row]:
    text = open(path).read()
    al, _ = observation.align(text)
    a = B.assemble_ex(al)
    name = name or os.path.relpath(path, observation.HANDOVER)[:-len('.agx3s')]
    rows = []
    for i, (op, toks) in enumerate(resolve_tokens(al, a)):
        bb = a.data[a.offsets[i]:a.offsets[i] + a.lengths[i]]
        cls, own, conf = classify(op, toks, bb, enc)
        rows.append(Row(name, i, op, ', '.join(toks), bb.hex(), own, cls, conf))
    return rows


def ktab_rows(enc=None, mode: str = 'generic', restrict: bool = True) -> List[Row]:
    """the 223 kernels. mode 'generic' (table only): the forms file holds exactly these corpus tuples, so exact-first would compare Apple's bytes with themselves"""
    from . import ktabcheck as KC
    rows = []
    for r in KC.collect():
        if not r.dis:
            continue
        m = re.match(r'op(\d+)\s*(.*)$', r.dis)
        toks = [t.strip() for t in m.group(2).split(',')] if m.group(2).strip() else []
        if r.dis_bytes is None:
            continue
        cls, own, conf = classify(int(m.group(1)), toks, r.dis_bytes, enc, mode, restrict)
        rows.append(Row('ktab:' + r.kernel, r.index, int(m.group(1)), ', '.join(toks), r.dis_bytes.hex(), own, cls, conf))
    return rows


def all_rows(enc=None) -> List[Row]:
    rows = []
    for p in observation.listings():
        rows += handover_rows(p, enc)
    rows += ktab_rows(enc)
    return rows


def counts(rows: List[Row]) -> Dict[str, int]:
    return dict(collections.Counter(r.cls for r in rows))


def refusal_property(reason: str) -> str:
    """the operand property outside the table, from the encoder's refusal text (short, stable)"""
    if reason.startswith('id not table-usable'):
        return 'id not table-usable (random failures / corpus mismatches in verify.tsv) and the tuple is not in the forms file'
    m = re.search(r'operand (\d+): register (\S+) is outside the source/destination domain', reason)
    if m:
        return 'operand %s: register %s outside the need domain of the form' % (m.group(1), m.group(2))
    m = re.search(r'operand (\d+): (U\d+/\d+) is outside', reason)
    if m:
        return 'operand %s: uniform %s outside the need domain' % (m.group(1), m.group(2))
    if 'refused instead of truncating' in reason:
        m = re.search(r'operand (\d+): immediate (\S+) has bits (\S+)', reason)
        return 'operand %s: immediate bits %s not encoded by the selected variant (immediate %s)' % ((m.group(1), m.group(3), m.group(2)) if m else ('?', '?', '?'))
    if 'refused by Apple' in reason:
        return reason.split(': ', 1)[-1][:90]
    if 'no variant of length' in reason or 'no variant accepts' in reason:
        return re.sub(r'\s+', ' ', reason.split('no variant accepts the operands: ')[-1])[:150]
    if 'is not in the enumerated registers' in reason:
        return re.sub(r'^.*?(operand \d+: \S+ is not in the enumerated registers).*$', r'\1', reason)
    return reason[:120]


def write_tsv(rows: List[Row], path: str):
    with open(path, 'w') as fh:
        fh.write('# Own encoder (tools/agx3c/enc, table version 2, table-usable ids only + forms tuples) against the black box agx3mcasm.py, instruction by instruction.\n')
        fh.write('# kernel: hand-over listing (k1/k01 ...) or ktab:<name> (the 223 hardware kernels; operands = the black box dis of the real bytes). class: same | own-refuses | DIFFERENT.\n')
        fh.write('# Generated by tools/agx3c/asm/compare.py (python3 -m tools.agx3c.asm compare).\n')
        fh.write('kernel\tindex\tid\toperands\tblackbox_hex\town_hex_or_refusal\tclass\tconfidence\n')
        for r in rows:
            fh.write('\t'.join([r.kernel, str(r.index), str(r.op), r.operands, r.bb_hex, r.own, r.cls, r.confidence]) + '\n')


def all_rows_final(enc=None) -> List[Row]:
    """the rows of enc-vs-blackbox.tsv: hand-over listings (exact-first, table-usable ids) + the 223 kernels (table only, table-usable ids: the forms file IS the corpus, so exact-first
    would compare Apple's bytes with themselves)"""
    rows = []
    for p in observation.listings():
        rows += handover_rows(p, enc)
    rows += ktab_rows(enc, 'generic', True)
    return rows


def e17_text(rows: List[Row], date: str = '2026-11-21') -> str:
    from tools.agx3c.enc import encode as E
    enc = E.default_encoder()
    ho = [r for r in rows if not r.kernel.startswith('ktab:')]
    kt = [r for r in rows if r.kernel.startswith('ktab:')]
    out = ['', '---', '## E17 (agxgen, %s): encoder vs black box on compiler output' % date,
           'Own encoder (tools/agx3c/enc, table version 2, ids with zero mismatches in verify.tsv + forms-file tuples only) against the assembler of the hardware run as a black box (listing in, bytes out),',
           'instruction by instruction. Rows: inventory/enc-vs-blackbox.tsv. This section supersedes the 512-tuple list of request E16 (re-request-forms.tsv): the cases below are the real ones.',
           'Operands: the compiler\'s kernels k01..k12 and the probes (27 listings, k1 k2 k1-ra k2-ra: %d instructions) and the 223 hardware kernels of agx_ktab_data.h (%d instructions, operands = the black box\'s dis of the real bytes).' % (len(ho), len(kt)),
           'Counts, compiler listings: %s; hardware kernels (table only, no forms file): %s.' % (counts(ho), counts(kt)),
           '', '**DIFFERENT (own encoder gave other bytes with confidence exact or table-usable = a table error):** ' + ('none.' if not any(r.cls == 'DIFFERENT' for r in rows) else '')]
    for r in rows:
        if r.cls == 'DIFFERENT':
            out.append('* %s #%d op%d %s: black box %s, table %s' % (r.kernel, r.index, r.op, r.operands, r.bb_hex, r.own))
    # supplementary: the table on non-usable ids (what the gate keeps out)
    un = ktab_rows(enc, 'generic', False)
    n_diff = sum(1 for r in un if r.cls == 'DIFFERENT')
    out += ['', 'Supplementary (why the zero-mismatch gate exists): with the gate off the table gives other bytes than the black box for %d of %d corpus instructions of the 223 kernels (all in ids that verify.tsv lists with failures: %s).' % (
        n_diff, len(un), ', '.join('%d (%d)' % kv for kv in sorted(collections.Counter(r.op for r in un if r.cls == 'DIFFERENT').items(), key=lambda x: -x[1]))),
        '', '**own-refuses, per id (what is outside the table; compiler listings first, then the hardware kernels):**', '',
        '| id | refused (compiler / hw kernels) | operand property outside the table |', '|---|---|---|']
    ids = sorted({r.op for r in rows if r.cls == 'own-refuses'}, key=lambda i: (-sum(1 for r in ho if r.op == i and r.cls == 'own-refuses'), i))
    for i in ids:
        rh = [r for r in ho if r.op == i and r.cls == 'own-refuses']
        rk = [r for r in kt if r.op == i and r.cls == 'own-refuses']
        props = collections.OrderedDict()
        for r in rh + rk:
            if r.own.startswith('id not table-usable'):
                props['id not table-usable: %s; tuple not in forms file' % r.own[r.own.index('(') + 1:-1].replace('verify.tsv: ', '')] = 1
            else:
                m = re.search(r'operand (\d+): register (\S+) outside', refusal_property(r.own))
                if m:
                    props.setdefault('source register outside the need domain of operand %s' % m.group(1), set()).add(m.group(2))
                else:
                    props[refusal_property(r.own)] = 1
        txt = '; '.join(k + (': ' + ','.join(sorted(v, key=lambda x: int(x[1:]) if x[1:].isdigit() else 0)) if isinstance(v, set) else '') for k, v in props.items())
        out.append('| %d | %d / %d | %s |' % (i, len(rh), len(rk), txt[:420]))
    out += ['', 'Reading: every id that is not `table-usable` has no tuple coverage for the compiler\'s operands (lddev 13555 / stdev 17333 flags and index registers, flag compares 11169, compares 12297, '
            'conversions 12104, selects 12290, ...); the usable ids (443, 11079, 11082, 11756, 11757, 14496, 15312, 16959, 17166, 17880, ...) refuse because the SOURCE register is not in the need rows of the form '
            '(the compiler uses R1.. where the probing saw R0 / R2 only). Widening the source-register domains of those need rows and a probe of the non-usable ids at the compiler\'s operand shapes '
            '(rows of the tsv, `own-refuses`) closes it. The bytes of every row are the black box\'s: the tsv is the list of tuples to add to the forms file.', '']
    return '\n'.join(out)

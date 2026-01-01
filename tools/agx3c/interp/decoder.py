# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Bytes -> Insn, from encodings learned by tools/agx3c/gen_forms.py (forms_data.json).

The ISA reference has no bit layout (docs/INTERP-GAPS.md). Two learned structures stand in for it:
  * a decision tree over the first 22 bytes that names (opcode id, byte length) of the instruction at an offset (trained on every distinct instruction of the DB table `insns`,
    with random bytes after each instruction's end so that it cannot lean on the next instruction),
  * per (opcode id, length) one decoder for each operand atom (kind and number) fitted to instruction bits (subset opcodes only).
An instruction whose opcode is outside the subset decodes to Insn(op, [], length): the interpreter then raises Unsupported(op) and the oracle test counts it as a blocker.
A subset instruction with an operand value never seen in the training data decodes with that operand as ('?', 0).
Exemplars: the exact bytes of every instruction of the project's kernel table (tools/agx3asm/gen_ktab*.py text aligned with the assembled bytes, last-use modifiers recomputed like
lint_lastuse.fix_lines) decode to the operands of that text; the learned forms generalise from the captured corpus.
"""
import json
import os
from .insn import Insn
from . import names

HERE = os.path.dirname(os.path.abspath(__file__))
_D = None
MAXLEN = 22


class DecodeError(Exception):
    def __init__(self, offset, msg=''):
        Exception.__init__(self, 'cannot decode at byte %d %s' % (offset, msg))
        self.offset = offset


def _data():
    global _D
    if _D is None:
        d = json.load(open(os.path.join(HERE, 'forms_data.json')))
        by = {}
        for f in d['forms']:
            by[(f['op'], f['len'], f['sig'], f['var'])] = f
        _D = (d['classes'], d['tree'], by, d.get('exemplars', {}))
    return _D


def _atom(d, x):
    t = d[0]
    if t == 'c':
        return d[1]
    if t == 'l':
        v = d[1]
        for k, b, inv in d[2]:
            v |= (((x >> b) & 1) ^ inv) << k
        return v
    if t == 's':
        u = 0
        for k, b, inv in d[2]:
            u |= (((x >> b) & 1) ^ inv) << k
        if u >> (d[1] - 1):
            u -= 1 << d[1]
        return u & ((1 << 64) - 1)
    if t == 't':
        key = [(x >> b) & 1 for b in d[1]]
        for kk, vv in d[2]:
            if kk == key:
                return vv
    return None


def decode_form(f, x):
    """-> operand list; an operand whose atoms cannot be decoded (value unseen in training) is ('?', 0): the interpreter fails only if it needs it"""
    out = []
    dec = f['dec']
    for i in range(f['nsl']):
        kind, num = _atom(dec[2 * i], x), _atom(dec[2 * i + 1], x)
        if kind is None or num is None:
            out.append(('?', 0))
        else:
            out.append((kind, num))
    return out


def classify(code, off):
    """-> (opcode id, length, operand-kind signature) of the instruction at off, by the learned tree"""
    classes, tree, _, _e = _data()
    chunk = bytes(code[off:off + MAXLEN]).ljust(MAXLEN, b'\0')
    x = int.from_bytes(chunk, 'little')
    n = 0
    while True:
        b, z, o = tree[n]
        c = o if (x >> b) & 1 else z
        if c < 0:
            return tuple(classes[-1 - c])
        n = c


def decode_one(code, off=0):
    _, _, by, ex = _data()
    op, ln, sg, var = classify(code, off)
    if off + ln > len(code):
        raise DecodeError(off, 'instruction runs past the end')
    raw = bytes(code[off:off + ln])
    e = ex.get(raw.hex())
    if e is not None:
        return Insn(e[0], [tuple(o) for o in e[1]], ln, off, raw)
    if op in names.NAMES:
        x = int.from_bytes(raw, 'little')
        f = by.get((op, ln, sg, var))
        if f is None:
            raise DecodeError(off, 'op%d length %d: no learned form (%s)' % (op, ln, raw.hex()))
        return Insn(op, decode_form(f, x), ln, off, raw)
    return Insn(op, [], ln, off, raw)


def decode(code):
    """whole program -> [Insn]; the stream must end with `end` (706) exactly at its end"""
    code = bytes(code)
    out, off = [], 0
    while off < len(code):
        i = decode_one(code, off)
        out.append(i)
        off += i.length
        if i.op == 706:
            break
    if off != len(code) or not out or out[-1].op != 706:
        raise DecodeError(off, 'stream does not end with `end` at its last byte')
    return out

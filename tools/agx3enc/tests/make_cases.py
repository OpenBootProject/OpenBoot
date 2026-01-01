#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Decode every unique corpus instruction with the ORACLE (Apple's disassembler under Unicorn), re-encode it with the oracle, write cases for the C test.
    python tests/make_cases.py OUT.tsv [--corpus ./scratch/agx3enc-corpus] [--procs 8]
Row: group  source  id  hex  opcode  ops(kind:value,...)  oracle_encoding_hex   (oracle_encoding empty = the oracle refuses). Decode failures are written with opcode -1."""
import argparse, multiprocessing as mp, os, sys
sys.path.insert(0, os.environ.get('AGX3_ASM', os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../agx3asm')))
from agx3mc import AGX3MC  # noqa

FILES = ('capture.tsv', 'ktab.tsv', 'compiler.tsv')

TEXT = False

def work(rows):
    mc = AGX3MC()
    out = []
    asm = None
    if TEXT:
        from agx3mcasm import McAsm
        asm = McAsm(mc)
    for grp, src, oid, hx, *extra in rows:
        if TEXT:           # ops from the operand TEXT of the row (what the compiler hands to the encoder), not from decoding the bytes
            from agx3mc import Inst
            try:
                r = asm.to_mc(extra[0])
                i = Inst(3, len(hx) // 2, r[0], r[1]) if r else None
            except Exception:
                i = None
        else:
            try:
                i = mc.decode(bytes.fromhex(hx))
            except Exception:
                i = None
        if i is None or i.size == 0 or i.status == 0:
            out.append((grp, src, oid, hx, -1, '', '') + tuple(extra[:1]))
            continue
        try:
            enc = mc.encode(i.opcode, i.ops).hex()
        except Exception:
            enc = ''
        def fmt(k, v):
            if k == 5:      # target expression (uniform register): dump the two objects, the C side rebuilds them
                return '5:%s:%s' % (mc.env.r(v, 0x28).hex(), mc.env.r(mc.env.u64(v + 0x18), 0x28).hex())
            return '%d:%d' % (k, v)
        out.append((grp, src, oid, hx, i.opcode, ','.join(fmt(k, v) for k, v in i.ops), enc) + tuple(extra[:1]))
    return out

if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('out'); ap.add_argument('--corpus', default='./scratch/agx3enc-corpus'); ap.add_argument('--procs', type=int, default=8)
    ap.add_argument('--files', default=','.join(FILES)); ap.add_argument('--text', action='store_true'); ap.add_argument('--rows', action='store_true', help='keep every row (no de-duplication)')
    a = ap.parse_args()
    TEXT = a.text
    seen = {}
    for f in a.files.split(','):
        for ln in open(os.path.join(a.corpus, f)):
            p = ln.rstrip('\n').split('\t')
            hx = p[3]
            key = hx + ('\t' + p[4] if a.text else '')
            if a.rows: key = (f, len(seen))
            if key not in seen:
                seen[key] = [p[0], p[1], p[2], hx] + ([p[4]] if a.text else [])
            else:
                pass
    rows = list(seen.values())
    chunks = [rows[i::a.procs] for i in range(a.procs)]
    with mp.Pool(a.procs) as pool:
        res = pool.map(work, chunks)
    n = 0
    with open(a.out, 'w') as f:
        for r in res:
            for row in r:
                f.write('\t'.join(str(x) for x in row) + '\n'); n += 1
    print('cases', n)

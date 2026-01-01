#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Compute / blit capture decode (macOS 27.3, Apple M5 Pro): the CDM commands of a capture and what each launch names.

usage: extract.py <capdir> [--pass K] [--out FILE]

The capture view is d000 overlaid by d00(2K) (G3DEC / G4DEC section 0: a later armed commit dumps only the regions that changed); the default K
is the last armed commit of the case (the highest d00(2K) present), the 'after' view is d001 overlaid by d00(2K+1).

Records: the compute command in the IOGPU kernel-command pool ({0x10000, S = 0x358}, usz 0x268, capture.COMPUTE_KINDS); user[0] = the CDM control
stream VA, user[12] = the stream end. Several records (a reused ring, G4DEC section 0): every one is printed, the one with the highest user[24]
(the per-command stamp) marked. Without a record the dumps are scanned for launch words (the old extract.py rule, widened as below).

CDM stream words (G6DEC section 1):
  direct launch, 10 words: w0 (bit 27 clear) | w1 = state VA[47:38] << 22 | n158 << 3 | w2 = state VA >> 6 | 0x40000001 | threads x y z | local x y z
  indirect launch, 9 words: w0 bit 27 set | w1 | w2 | 0x40000001 | argument VA >> 32 | argument VA low | local x y z  (the group counts are read
    by the hardware from the argument record, 3 u32)
  barrier 0x60000160 | bit 12 (0x60001160: between dispatches of one command, after an image write); end 0x40000000.
Per launch: the state block (USC ESL program) and, when tools/agx3asm loads (it needs the unicorn of ./scratch/agxmetal-g17x/emu/uv/bin/python),
its disassembly with the values ldimm / lddev load (as G4DEC's esl.py); the shader named by ldshdr (bytes, disassembly); the argument record.
"""
import sys, os, re, struct

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, ROOT)
from tools.agxgen import capture   # noqa: E402

BARRIER = 0x60000160
END = 0x40000000

_asm = None


def disassembler():
    """agx3asm's McAsm or None (it needs unicorn; extract.sh runs this with the system python, where it is absent)"""
    global _asm
    if _asm is None:
        try:
            sys.path.insert(0, os.path.join(ROOT, 'tools', 'agx3asm'))
            import agx3mc, agx3mcasm
            _asm = agx3mcasm.McAsm(agx3mc.AGX3MC())
        except Exception:
            _asm = False
    return _asm or None


def view(d, k=None):
    """(before dumps, after dumps, K) of the capture view of armed commit K"""
    if k is None:
        k = 0
        while os.path.isdir(os.path.join(d, 'd%03d' % (2 * k + 2))): k += 1
    before = ('d000',) if not k else ('d000', 'd%03d' % (2 * k))
    after = ('d001',) if not k else ('d001', 'd%03d' % (2 * k + 1))
    return before, after, k


def u32s(b):
    return list(struct.unpack('<%dI' % (len(b) // 4), b[:len(b) // 4 * 4]))


def is_launch(w, i):
    return i + 9 <= len(w) and w[i] >> 29 == 0 and w[i + 3] == 0x40000001


def launch_at(w, i, va):
    """the launch whose word 0 is w[i] (stream VA va of that word): dict, or None"""
    if not is_launch(w, i): return None
    w0 = w[i]
    L = dict(va=va, w0=w0, w1=w[i + 1], w2=w[i + 2], indirect=bool(w0 >> 27 & 1),
             state=((w[i + 1] >> 22) << 38) | (w[i + 2] << 6), n158=w[i + 1] >> 3 & 0x3ffff)
    if L['indirect']:
        L.update(args=w[i + 4] << 32 | w[i + 5], local=tuple(w[i + 6:i + 9]), n=9)
    else:
        if i + 10 > len(w): return None
        L.update(threads=tuple(w[i + 4:i + 7]), local=tuple(w[i + 7:i + 10]), n=10)
    L['words'] = w[i:i + L['n']]
    return L


def walk(cap, va, end=None, limit=0x4000):
    """the CDM stream from va: [('launch', L) | ('barrier', va, word) | ('end', va) | ('unknown', va, word)]"""
    n = (end - va + 4) if end and end > va else limit
    b = cap.gread(va, min(n, limit)) or b''
    w = u32s(b)
    out, i = [], 0
    while i < len(w):
        x, a = w[i], va + 4 * i
        if x == END:
            out.append(('end', a)); break
        if x & ~0x1000 == BARRIER:
            out.append(('barrier', a, x)); i += 1; continue
        L = launch_at(w, i, a)
        if not L:
            out.append(('unknown', a, x)); break
        out.append(('launch', L)); i += L['n']
    return out


def scan(cap):
    """launches anywhere in the dumps (no compute record): [(cpu, L)]"""
    out = []
    for a in cap.starts:
        w = u32s(cap.cread(a, cap.sizes[a]) or b'')
        for i in range(len(w) - 10):
            L = launch_at(w, i, 0)
            if not L: continue
            nxt = i + L['n']
            if nxt < len(w) and (w[nxt] & ~0x1000 == BARRIER or w[nxt] == END or is_launch(w, nxt)):
                out.append((a + 4 * i, L))
    return out


def hexlines(b, base, maxlines=48):
    out = []
    for o in range(0, len(b), 16):
        if any(b[o:o + 16]):
            out.append('    %012x %s' % (base + o, b[o:o + 16].hex(' ')))
            if len(out) >= maxlines: out.append('    ...'); break
    return out


def ldshdr_va(st):
    """the shader VA of the first ldshdr in a state block (byte form: b0 & 0x3f = 7, b2 & 0xc7 = 0x40, b3 = 0x0e, b4..5 = 0, behind the
    specLM word ..0c), or None"""
    for k in range(8, len(st) - 10):
        b = st[k:k + 10]
        if b[0] & 0x3f == 7 and b[2] & 0xc7 == 0x40 and b[3] == 0x0e and b[4] == 0 and b[5] == 0 and st[k - 5] == 0x0c:
            return (int.from_bytes(b[0:2], 'little') & 0xffc0) | int.from_bytes(b[6:10], 'little') << 16
    return None


def esl(cap, data, P):
    """disassembly of an ESL program with the ldimm / lddev values (G4DEC esl.py); returns ({U index: value}, [shader VAs of ldshdr])"""
    asm = disassembler()
    R, U, sh = {}, {}, []
    if not asm:
        for l in hexlines(data, 0): P(l)
        v = ldshdr_va(data)
        return U, [v] if v else []
    for off, n, t, _ in asm.disassemble(data):
        line = '    %4x %-28s %s' % (off, data[off:off + n].hex(), t)
        m = re.match(r'op12715 R(\d+), #0x0, #(0x[0-9a-f]+)', t)
        if m: R[int(m.group(1))] = int(m.group(2), 16)
        m = re.match(r'op(13588|13579|13561|13582|13555|13564|13570) (\S+), .*?, (R\d+)_(R\d+), #(0x[0-9a-f]+), #(0x[0-9a-f]+), #(0x[0-9a-f]+), #(0x[0-9a-f]+)', t)
        if m:
            lo, hi = int(m.group(3)[1:]), int(m.group(4)[1:])
            if lo in R and hi in R:
                a = (R[lo] | R[hi] << 32) + int(m.group(7), 16)
                dst = [int(x[1:]) for x in m.group(2).rstrip(',').split('_') if re.match(r'R\d+$', x)]
                vals = u32s(cap.gread(a, 4 * len(dst)) or b'')
                for r, v in zip(dst, vals): R[r] = v
                line += '    <- [%x] = %s' % (a, ' '.join('%08x' % v for v in vals))
        m = re.match(r'op612 U(\d+)/4, .*?, R(\d+), ', t)
        if m and int(m.group(2)) in R: U[int(m.group(1))] = R[int(m.group(2))]
        m = re.match(r'op12942 #0x[0-9a-f]+, #0x[0-9a-f]+, #(0x[0-9a-f]+)', t)
        if m: sh.append(int(m.group(1), 16))
        P(line)
        if n == 0 or '; end' in t or t.startswith('<undecodable'): break
    return U, sh


def umap(U):
    out, ks, i = [], sorted(U), 0
    while i < len(ks):
        k = ks[i]
        if k % 2 == 0 and k + 1 in U and (U[k] | U[k + 1] << 32) >= 1 << 32:
            out.append('U%d/8=%x' % (k, U[k] | U[k + 1] << 32)); i += 2
        else:
            out.append('U%d=%08x' % (k, U[k])); i += 1
    return ' '.join(out)


def show_launch(cap, cap_after, L, P, n):
    P('  LAUNCH %d at %x: %s' % (n, L['va'], ' '.join('%08x' % x for x in L['words'])))
    if L['indirect']:
        a = cap.gread(L['args'], 12)
        b = cap_after.gread(L['args'], 12) if cap_after else None
        P('    indirect: w0 %08x (bit 27), state %x, n158 %d, argument record %x = %s (after: %s), local %s' % (
            L['w0'], L['state'], L['n158'], L['args'], ' '.join('%d' % x for x in u32s(a or b'')) or '-',
            ' '.join('%d' % x for x in u32s(b or b'')) or '-', 'x'.join('%d' % x for x in L['local'])))
    else:
        P('    direct: w0 %08x (bit 19 %d, bit 23 %d), state %x, n158 %d, threads %s, local %s' % (
            L['w0'], L['w0'] >> 19 & 1, L['w0'] >> 23 & 1, L['state'], L['n158'], 'x'.join('%d' % x for x in L['threads']), 'x'.join('%d' % x for x in L['local'])))
    st = cap.gread(L['state'], 0x400) or b''
    P('    STATE %x' % L['state'])
    U, sh = esl(cap, st, P)
    if U: P('    UMAP', umap(U))
    for s in sh[:1]:
        code = cap.gread(s, 0x400) or b''
        P('    SHADER %x' % s)
        asm = disassembler()
        if asm:
            for off, k, t, _ in asm.disassemble(code):
                P('    %4x %-28s %s' % (off, code[off:off + k].hex(), t))
                if k == 0 or '; stop' in t or '; end' in t or t.startswith('<undecodable'): break
        else:
            for l in hexlines(code[:0x100], s): P(l)


def main(d, k=None, out=None, quiet=False):
    before, after, k = view(d, k)
    cap = capture.Cap(d, before)
    cap_after = capture.Cap(d, after) if os.path.isdir(os.path.join(d, after[-1])) else None
    fo = open(out, 'w') if out else None
    def P(*a):
        t = ' '.join(str(x) for x in a)
        if not quiet: print(t)
        if fo: fo.write(t + '\n')
    recs = cap.records(capture.COMPUTE_KINDS)
    P('capture %s view %s (armed commit %d): compute records %d' % (d, '+'.join(before), k, len(recs)))
    top = max(recs, key=lambda r: struct.unpack_from('<Q', r['rec'], 0xc0)[0]) if recs else None
    nl = 0
    for n, r in enumerate(recs):
        u = r['rec']
        q = lambda i: struct.unpack_from('<Q', u, 8 * i)[0]
        P('== compute record %d at cpu %x S 0x%x usz 0x%x%s' % (n, r['cpu'], r['S'], r['usz'], '  (highest user[24]: the capture command)' if r is top else ''))
        P('  user words:', ' '.join('%d:%x' % (i, q(i)) for i in range(len(u) // 8) if q(i)))
        P('  trailer:', ' '.join('%08x' % x for x in u32s(r['tail'])))
        items = walk(cap, q(0), q(12))
        P('  CDM stream %x..%x: %d launches, %d barriers' % (q(0), q(12), sum(1 for x in items if x[0] == 'launch'), sum(1 for x in items if x[0] == 'barrier')))
        for x in items:
            if x[0] == 'launch':
                show_launch(cap, cap_after, x[1], P, nl); nl += 1
            elif x[0] == 'barrier': P('  BARRIER at %x: %08x' % (x[1], x[2]))
            elif x[0] == 'end': P('  END at %x' % x[1])
            else: P('  UNKNOWN word at %x: %08x (stream walk stopped)' % (x[1], x[2]))
    if not recs:
        for cpu, L in scan(cap):
            P('== launch found by scan at cpu %x' % cpu)
            show_launch(cap, cap_after, L, P, nl); nl += 1
    if fo: fo.close()
    cap.close()
    if cap_after: cap_after.close()
    return recs, nl


if __name__ == '__main__':
    a = sys.argv[1:]
    if not a or a[0].startswith('-'):
        sys.exit(__doc__)
    kk = int(a[a.index('--pass') + 1]) if '--pass' in a else None
    of = a[a.index('--out') + 1] if '--out' in a else None
    main(a[0], kk, of)

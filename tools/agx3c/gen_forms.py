#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gen_forms: learn the byte encodings of the subset instructions from the GPU knowledge DB (read-only) and write interp/forms_data.json.

The ISA reference gives opcode ids and operand roles but no bit layout. The DB table `insns` holds 27,796 distinct instructions of the captured Apple shaders with their
bytes and the operand text of Apple's own disassembler (a prior, project-internal step; nothing of Apple's code is run here). For every (opcode id, byte length) the bits that
are the same in all samples become the form's fixed pattern; every operand atom (kind, number) is then fitted to instruction bits: bit-linear when every value bit maps to one
instruction bit (registers, immediates), else a lookup table over the minimal set of bits that determine it. Values never seen cannot be decoded: the decoder returns None.

    python3 tools/agx3c/gen_forms.py            # reads ./scratch/agx3c-scratch/insns.json if present, else asks gpudb (read-only `sql`) and caches it
"""
import collections
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..'))
from tools.agx3c import subset  # noqa: E402
from tools.agx3c.interp.layout import LAYOUT  # noqa: E402
from tools.agx3c.interp.textasm import friendly, text_program  # noqa: E402
MASKED_PATHS = {'cf_ret', 'cf_br_f_lt'}   # tools/agx3asm/lint_lastuse.py MASKED_PATHS: these two kernels are assembled without fix_lines

GPUDB = '<repo>/tools/gpudb/gpudb.py'
SCRATCH = './scratch/agx3c-scratch'
OUT = os.path.join(HERE, 'interp', 'forms_data.json')


def load_rows():
    cache = os.path.join(SCRATCH, 'insns.json')
    if not os.path.exists(cache):
        os.makedirs(SCRATCH, exist_ok=True)
        out = subprocess.run([sys.executable, GPUDB, '--json', 'sql', 'select distinct opcode_id,mnemonic,operands,length,bytes from insns'], capture_output=True, text=True, check=True).stdout
        open(cache, 'w').write(out)
    return json.load(open(cache))


def parse_slot(t):
    t = t.strip()
    if t.startswith('#'):
        return ['#', int(t[1:], 0)]
    m = re.fullmatch(r'R(\d+)([LH]?)', t)
    if m:
        return ['R' + m.group(2), int(m.group(1))]
    m = re.fullmatch(r'R(\d+)((?:_R\d+)+)', t)
    if m:
        return ['Rx%d' % (1 + len(m.group(2).split('_')) - 1), int(m.group(1))]
    m = re.fullmatch(r'U(\d+)/(\d+)', t)
    if m:
        return ['U/' + m.group(2), int(m.group(1))]
    m = re.fullmatch(r'FLAG(\d+)', t)
    if m:
        return ['FLAG', int(m.group(1))]
    return [t, 0]


def parse(opstr):
    return [parse_slot(t) for t in opstr.split(',')] if opstr else []


def learn_form(samples, nbytes):
    """samples: [(int of the little-endian bytes, [[kind, num], ...])] -> form dict"""
    nbits = nbytes * 8
    X = [s[0] for s in samples]
    allor, allnand = 0, (1 << nbits) - 1
    for x in X:
        allor |= x
        allnand &= x
    varied = allor & ~allnand
    fixed_mask = ((1 << nbits) - 1) & ~varied
    fixed_val = X[0] & fixed_mask
    nsl = len(samples[0][1])
    A = []
    for s in samples:
        row = []
        for kind, num in s[1]:
            row += [kind, num]
        A.append(row)
    natoms = 2 * nsl
    dec = [None] * natoms
    vbits = [b for b in range(nbits) if varied >> b & 1]
    cand = {}
    def known(a):
        return [i for i in range(len(X)) if A[i][a] is not None]
    for a in range(natoms):
        ki = known(a)
        if not ki:
            dec[a] = ['u']
            continue
        vals = [A[i][a] for i in ki]
        Xa = [X[i] for i in ki]
        if len(set(vals)) == 1:
            dec[a] = ['c', vals[0]]
            continue
        if a % 2 == 1:
            ks = {}
            for k in range(max(vals).bit_length()):
                col = [(v >> k) & 1 for v in vals]
                if len(set(col)) == 1:
                    ks[k] = None
                    continue
                cs, bestf = [], 0.0
                for b in vbits:
                    bc = [(x >> b) & 1 for x in Xa]
                    agree = sum(1 for p_, q_ in zip(bc, col) if p_ == q_)
                    f_ = max(agree, len(col) - agree) / float(len(col))
                    if f_ > bestf + 1e-12:
                        bestf, cs = f_, [(b, 0 if agree * 2 >= len(col) else 1)]
                    elif abs(f_ - bestf) <= 1e-12:
                        cs.append((b, 0 if agree * 2 >= len(col) else 1))
                if bestf < 0.97:
                    cs = []
                ks[k] = cs
            cand[a] = (vals, ks, Xa)
    assign = {}
    for _ in range(3):
        for a, (vals, ks, Xa) in cand.items():
            for k, cs in ks.items():
                if cs is None or (a, k) in assign:
                    continue
                cs2 = [c for c in cs if not any(o[0] == c[0] for key, o in assign.items() if key != (a, k))]
                if len(cs2) == 1:
                    assign[(a, k)] = cs2[0]
    for a, (vals, ks, Xa) in cand.items():
        for k, cs in ks.items():
            if cs is None or (a, k) in assign:
                continue
            free = [c for c in cs if not any(o[0] == c[0] for o in assign.values())]
            if free:
                assign[(a, k)] = free[0]
    for a, (vals, ks, Xa) in cand.items():
        mapping = {k: assign[(a, k)] for k in ks if ks[k] is not None and (a, k) in assign}
        if not all(ks[k] is None or k in mapping for k in ks):
            continue
        const_bits = 0
        for k, cs in ks.items():
            if cs is None:
                const_bits |= (vals[0] >> k & 1) << k

        def recon(x):
            v = const_bits
            for k, (b, inv) in mapping.items():
                v |= (((x >> b) & 1) ^ inv) << k
            return v
        if sum(1 for x, v in zip(Xa, vals) if recon(x) == v) >= 0.95 * len(vals):
            dec[a] = ['l', const_bits, [[k, b, inv] for k, (b, inv) in sorted(mapping.items())]]
    used = set()
    for d in dec:
        if d and d[0] == 'l':
            for k, b, inv in d[2]:
                used.add(b)
    for a in range(natoms):
        if dec[a] is not None:
            continue
        ki = known(a)
        vals = [A[i][a] for i in ki]
        Xa = [X[i] for i in ki]
        D = []
        for b in vbits:
            m, ok = {}, True
            for x, v in zip(Xa, vals):
                bb = x >> b & 1
                if m.setdefault(v, bb) != bb:
                    ok = False
                    break
            if ok:
                D.append(b)
        D2 = [b for b in D if b not in used] or D

        def consistent(S):
            m = {}
            for x, v in zip(Xa, vals):
                key = tuple((x >> b) & 1 for b in S)
                if m.setdefault(key, v) != v:
                    return False
            return True
        S, rem = [], list(D2)
        while not consistent(S) and rem:
            best = None
            for b in rem:
                m = collections.defaultdict(set)
                for x, v in zip(Xa, vals):
                    m[tuple((x >> bb) & 1 for bb in S + [b])].add(v)
                score = sum(len(s) - 1 for s in m.values())
                if best is None or score < best[0]:
                    best = (score, b)
            S.append(best[1])
            rem.remove(best[1])
        if not consistent(S):
            dec[a] = ['f']
            continue
        m = {}
        for x, v in zip(Xa, vals):
            m[tuple((x >> b) & 1 for b in S)] = v
        dec[a] = ['t', S, [[list(k), v] for k, v in sorted(m.items(), key=lambda kv: str(kv))]]
    return dict(len=nbytes, mask=fixed_mask, val=fixed_val, n=len(X), nsl=nsl, dec=dec)


def failing(f):
    return sum(2 if a[0] == 'f' else 1 if a[0] == 't' else 0 for a in f['dec'])


def split_variants(samples, nbytes, depth=2):
    """one (op, length, signature) group can hold several encodings of the same operand kinds (e.g. a short and a long immediate form). If a single fit leaves non-linear
    atoms, split the group by the one instruction bit that makes the parts fit best, recursively. -> [(samples, form)]"""
    f = learn_form(samples, nbytes)
    if failing(f) == 0 or depth == 0 or len(samples) < 4:
        return [(samples, f)]
    X = [x for x, _ in samples]
    allor, allnand = 0, (1 << (8 * nbytes)) - 1
    for x in X:
        allor |= x
        allnand &= x
    best = None
    for b in range(8 * nbytes):
        if not (allor & ~allnand) >> b & 1:
            continue
        A = [t for t in samples if t[0] >> b & 1]
        B = [t for t in samples if not t[0] >> b & 1]
        if len(A) < 2 or len(B) < 2:
            continue
        sc = failing(learn_form(A, nbytes)) + failing(learn_form(B, nbytes))
        if best is None or sc < best[0]:
            best = (sc, A, B)
    if best is None or best[0] >= failing(f):
        return [(samples, f)]
    return split_variants(best[1], nbytes, depth - 1) + split_variants(best[2], nbytes, depth - 1)


def groups(rows, ops, extra):
    """-> {(op, length, signature, variant): (samples, form)}; the same split feeds the forms and the tree"""
    rs = collections.defaultdict(list)
    for x in rows:
        if x['opcode_id'] in ops:
            b = bytes.fromhex(x['bytes'])
            sl = parse(x['operands'])
            rs[(x['opcode_id'], x['length'], sig_of(sl))].append((int.from_bytes(b, 'little'), sl))
    for op, ln, xv, slots, _n in extra:
        rs[(op, ln, sig_of(slots))].append((xv, slots))
    out = {}
    for (op, ln, sg), samples in sorted(rs.items()):
        parts = split_variants(samples, ln)
        for i, (sm, f) in enumerate(parts):
            f['op'], f['sig'], f['var'] = op, sg, i if len(parts) > 1 else 0
            out[(op, ln, sg, f['var'])] = (sm, f)
    return out


def sig_of(slots):
    return ','.join(k for k, _ in slots)


def tree_items(rows, subset_ops, grp):
    """[(bytes, (op, length, signature, variant))]: signature and variant only for subset opcodes; the kernel-pair samples are inside `grp`"""
    items = {}
    for x in rows:
        if x['opcode_id'] not in subset_ops:
            items[(bytes.fromhex(x['bytes']), (x['opcode_id'], x['length'], '', 0))] = 1
    for (op, ln, sg, v), (sm, f) in grp.items():
        for xv, _sl in sm:
            items[(xv.to_bytes(ln, 'little'), (op, ln, sg, v))] = 1
    return list(items)


def build_tree(items, maxlen=22):
    """decision tree key=(opcode id, length, signature) <- the first 22 bytes, with don't-care bits: a bit at or beyond an instruction's own length belongs to the next
    instruction and is ignored, so a training row goes down BOTH branches of a split on such a bit. Returns (classes, nodes): node = [bit, zero_child, one_child],
    child < 0 is a leaf = class index -1 - child."""
    import math
    nb = maxlen * 8
    classes = sorted(set(k for _, k in items))
    cid = {c: i for i, c in enumerate(classes)}
    data = [(int.from_bytes(b, 'little'), 8 * len(b), cid[k]) for b, k in items]
    sys.setrecursionlimit(20000)
    nodes = []

    def ent(c):
        n = sum(c.values())
        return -sum(v * math.log2(v / n) for v in c.values())

    def rec(rs):
        c = collections.Counter(l for _, _, l in rs)
        if len(c) == 1:
            return -1 - rs[0][2]
        best = None
        for b in range(nb):
            a, z = collections.Counter(), collections.Counter()
            for x, ln, l in rs:
                if b >= ln:
                    a[l] += 1
                    z[l] += 1
                else:
                    (a if x >> b & 1 else z)[l] += 1
            if sum(a.values()) == len(rs) or sum(z.values()) == len(rs):
                continue
            e = ent(a) + ent(z)
            if best is None or e < best[0]:
                best = (e, b)
        if best is None:
            return -1 - c.most_common(1)[0][0]
        b = best[1]
        idx = len(nodes)
        nodes.append(None)
        zc = rec([t for t in rs if t[1] <= b or not t[0] >> b & 1])
        oc = rec([t for t in rs if t[1] <= b or t[0] >> b & 1])
        nodes[idx] = [b, zc, oc]
        return idx
    root = rec(data)
    assert root == 0 or not nodes
    return [list(c) for c in classes], nodes


STORES = {17333, 17297, 17342, 17360, 17351, 17339, 14209, 14206, 615, 12634, 12635, 10914, 10915, 10918, 10919, 10962, 10963, 12667}
FRIENDLY_OP = {'rld': 14980, 'lddev.14': 13555, 'stdev.10': 17333, 'stdev.8': 17333, 'ldimm': 12715, 'nop': 14404, 'end': 706}


def kernel_lines():
    """name -> list of source lines (labels removed) of the kernel table's generator text. Read from tools/agx3asm/gen_ktab.py's table() (pure data: the module imports no
    emulator at import time; its assembling functions, which would drive Apple's encoder, are never called here). The text is the generator's text BEFORE
    lint_lastuse.fix_lines, so the `#0x10` / `#0x20` source modifiers in it may differ from the assembled bytes: the learner treats them as unknown (None)."""
    sys.path.insert(0, os.path.join(HERE, '..', 'agx3asm'))
    import gen_ktab as G
    kd = os.path.join(HERE, '..', 'agx3asm', 'kernels')
    out = {}
    for e in G.table():
        if e.get('text'):
            ls = list(e['text'])
        elif e['head']:
            ls = [l.split(';')[0].strip() for l in open(os.path.join(kd, e['head'] + '.s')) if l.split(';')[0].strip()]
        else:
            ls = G.HEAD + G.waitbit(e['body']) + G.TAIL + ['end']
        out[e['name']] = list(ls)
    return out


def kernel_samples(rows, subset_ops):
    """[(op, length, int, slots)] from kernel code + generator text.

    Alignment of text lines to code bytes (the lengths are not in the text): all segmentations are searched; a line `opN` may have a length that the captured corpus shows for N
    (or any even length when N never occurs there), friendly lines their known length; the lengths must add up to the code size and the last instruction must be `end`. A
    segmentation scores one point per instruction whose (opcode, length) the DB-trained tree predicts at that offset; the best one is taken and a kernel with a tie is skipped.
    Source-modifier slots (the # after a register source) and label operands are unknown (None)."""
    from tools.agx3c.interp import ktab
    ks = ktab.by_name()
    lines = kernel_lines()
    dblen = collections.defaultdict(set)
    dbbytes = set()
    for x in rows:
        dblen[x['opcode_id']].add(x['length'])
        dbbytes.add((x['opcode_id'], x['bytes']))
    classes, nodes = build_tree([(bytes.fromhex(x['bytes']), (x['opcode_id'], x['length'], '')) for x in {(r['bytes'], r['opcode_id'], r['length']): r for r in rows}.values()])

    def classify(code, off):
        x = int.from_bytes(bytes(code[off:off + 22]).ljust(22, b'\0'), 'little')
        n = 0
        while True:
            b, z, o = nodes[n]
            c = o if (x >> b) & 1 else z
            if c < 0:
                return tuple(classes[-1 - c][:2])
            n = c
    FL = {'rld': [4, 8], 'lddev.14': [14], 'stdev.10': [10], 'stdev.8': [8], 'ldimm': [8, 2, 10], 'nop': [2], 'end': [4], 'iadd32': [12, 14, 8], 'imadd32': [14, 12]}
    FOP = {'rld': 14980, 'lddev.14': 13555, 'stdev.10': 17333, 'stdev.8': 17333, 'ldimm': 12715, 'nop': 14404, 'end': 706}
    samples, skipped, used = [], [], 0
    exemplars = {}
    for name, ls_all in lines.items():
        ls = [l for l in ls_all if not l.endswith(':')]
        code = ks[name].code
        n = len(ls)
        ops, cands = [], []
        for ln in ls:
            mn = ln.split()[0].rstrip(',')
            if re.fullmatch(r'op\d+', mn):
                ops.append(int(mn[2:]))
                cands.append(sorted(dblen.get(int(mn[2:]), set()) | set(range(4, 17, 2))))
            else:
                ops.append(FOP.get(mn))
                cands.append(FL.get(mn, list(range(2, 24, 2))))
        memo = {}

        def best(i, off):
            """-> (score, [paths]) with paths a list of length lists; at most 2 kept"""
            if (i, off) in memo:
                return memo[(i, off)]
            if i == n:
                r = (0, [[]]) if off == len(code) else ((0, [[]]) if off + 2 == len(code) and code[off:off + 2] == b'\x06\x00' and False else None)
                memo[(i, off)] = r
                return r
            res = None
            for L in cands[i]:
                if off + L > len(code):
                    continue
                if ls[i] == 'end' and code[off:off + 4] != bytes.fromhex('0e000000'):
                    continue
                sub = best(i + 1, off + L)
                if sub is None:
                    continue
                sc = sub[0] + (1 if ops[i] is not None and classify(code, off) == (ops[i], L) else 0) + (2 if ops[i] is not None and (ops[i], code[off:off + L].hex()) in dbbytes else 0)
                paths = [[L] + p for p in sub[1]]
                if res is None or sc > res[0]:
                    res = (sc, paths[:2])
                elif sc == res[0] and len(res[1]) < 2:
                    res = (sc, res[1] + paths[:1])
            memo[(i, off)] = res
            return res
        # an `end` that needs a 2-byte nop in front (the assembler pads): handle by trying the padded variant
        padded = False
        if ls[-1] == 'end' and (len(ls) < 2 or ls[-2] != 'nop') and code[-6:-4] == b'\x06\x00':
            ls = ls[:-1] + ['nop', 'end']        # the assembler put a 2-byte nop in front of `end` (4-byte alignment)
            n = len(ls)
            ops, cands = ops[:-1] + [14404, 706], cands[:-1] + [[2], [4]]
            padded = True
        r = best(0, 0)
        if r is None and not padded:
            ls2 = ls[:-1] + ['nop', 'end']
            ls, n = ls2, len(ls2)
            ops, cands = ops[:-1] + [14404, 706], cands[:-1] + [[2], [4]]
            memo.clear()
            r = best(0, 0)
            padded = True
        if os.environ.get('AGX3C_DEBUG'):
            print(name, r)
        if r is None or len(r[1]) != 1 or r[0] < max(1, n // 2):
            skipped.append(name)
            continue
        used += 1
        prog, labels, jumps = text_program(ls_all)
        lens = list(r[1][0])
        if padded:
            nop_at = len(ls) - 2                  # the padding nop sits in front of `end`; it is not in the text
            lens_text = lens[:nop_at] + lens[nop_at + 1:]
        else:
            lens_text = lens
        # recompute the last-use modifiers like lint_lastuse.fix_lines (the text marks every read #0x10)
        from tools.agx3c.interp import lastuse
        from tools.agx3c.interp.insn import Insn
        normal = name not in MASKED_PATHS and all(ins is not None and ins.op in LAYOUT for ins, _ in prog)
        fixes = {}
        if normal:
            try:
                pi = [ins for ins, _ in prog]
                tgt = {i: labels[l] for i, l in jumps.items()}
                for (i, mi, nm) in lastuse.renormalise(pi, lambda i: tgt.get(i)):
                    fixes[(i, mi)] = nm
            except KeyError:
                normal = False
        off = 0
        li = 0
        for pi_, ((ins, ln), L) in enumerate(zip(prog, lens_text)):
            if padded and pi_ == nop_at:
                off += lens[nop_at]                # skip the padding nop's bytes
            if ins is not None:
                ops = [list(o) for o in ins.ops]
                fr = friendly(ln) is not None
                for (i2, mi), nm in fixes.items():
                    if i2 == pi_:
                        ops[mi][1] = nm
                if not fr and not normal:
                    for i, (kind, num) in enumerate(ops):
                        if kind == '#' and num is not None and ((i >= 2 and ops[i - 1][0] in ('R', 'RL', 'RH')) or (i == 1 and ins.op in STORES)):
                            ops[i][1] = None
                bs = code[off:off + L]
                if ins.op in subset_ops and not getattr(ins, 'exemplar_only', False):
                    samples.append((ins.op, L, int.from_bytes(bs, 'little'), ops, name))
                if all(v is not None for _, v in ops):
                    exemplars[bs.hex()] = [ins.op, [list(o) for o in ops]]
            off += L
    return samples, skipped, used, exemplars


def fit_disp(rows, ops=(478, 482), width=15):
    """jump displacements are a signed 15-bit field (sign = bit 28, the bit that also marks the sign-extension bytes 4..9) spread over bits of the first 32 bits, the same for `b` (478) and `bn` (482): fitted on both opcodes' samples together (a forward
    478 never occurs in the captured corpus, a backward 482 neither). -> ['s', width, [[k, bit, inv]...]]"""
    S = []
    for x in rows:
        if x['opcode_id'] in ops and x['length'] == 10:
            d = parse(x['operands'])[1][1]
            d = d - (1 << 64) if d >> 63 else d
            S.append((d, int.from_bytes(bytes.fromhex(x['bytes']), 'little') & 0xffffffff))
    mp = []
    for k in range(width):
        col = [((d & ((1 << width) - 1)) >> k) & 1 for d, _ in S]
        if len(set(col)) == 1:
            continue
        cs = [(b, 0) for b in range(32) if [(w >> b) & 1 for _, w in S] == col] + [(b, 1) for b in range(32) if [1 - ((w >> b) & 1) for _, w in S] == col]
        assert cs, 'no bit for displacement bit %d' % k
        cs.sort(key=lambda c: c[0])
        mp.append([k, cs[0][0], cs[0][1]])
    return ['s', width, mp]


def build(grp, disp=None):
    forms = [f for (sm, f) in grp.values()]
    if disp:
        for f in forms:
            if f['op'] in (478, 482) and f['len'] == 10:
                f['dec'][3] = disp
    return forms


if __name__ == '__main__':
    rows = load_rows()
    extra, skipped, used, exemplars = kernel_samples(rows, set(subset.NAMES))
    print('kernel pairs: %d samples from %d kernels, %d kernels did not align: %s' % (len(extra), used, len(skipped), skipped[:12]))
    grp = groups(rows, set(subset.NAMES), extra)
    forms = build(grp, fit_disp(rows))
    classes, nodes = build_tree(tree_items(rows, set(subset.NAMES), grp))
    print('forms with a split group:', sum(1 for k in grp if k[3] > 0), 'still failing atoms:', sum(1 for _, f in grp.values() if failing(f)))
    json.dump(dict(source='gpudb insns table (read-only), learned by tools/agx3c/gen_forms.py', forms=forms, classes=classes, tree=nodes, exemplars=exemplars), open(OUT, 'w'), separators=(',', ':'))
    print(len(forms), 'forms', len(classes), 'classes', len(nodes), 'tree nodes ->', OUT, os.path.getsize(OUT), 'bytes')

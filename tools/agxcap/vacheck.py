#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Address check of a replay job (P9HANG round 14): every word of every staged segment and of the user block(s) that names a GPU VA, in each address form
gen_replay knows plus 32-bit code immediates, must point into a staged extent, and in a moved job (form b) every such word of the original layout that names a
moved segment must name the same byte at its new VA after the relocation.

Forms (gen_replay.scan_sites / extract_render):
  strong (an unstaged target refuses the build): the user block's address words (AGX_USER_ADDR_WORD_TABLE of win/gpu/agxumd/agx_user_block.h, the words the KMD checks),
  ESL pairs outside code heaps, shdr and jmp instructions in data segments, vdm6 words in low segments (a 0x4000002e launch at any 4-aligned offset), and the
  PPP FS blocks of low segments (gen_replay.ppf_sites: ppf6 = the fragment ESL program field (VA - 2^40) >> 6, cfb = cf_bindings - 2^40; round 14 D1).
  weak (an unstaged target is listed only): the other user-block q64 words that look like a VA (REC_NONPTR skipped), segment q64 in [2^32, 2^41) outside code
  heaps (descriptor tables hold u32 pairs that look like one), sh4 (q64 >> 4) in data segments without ESL pairs, the u32 {len << 6, VA} tables of the low heap,
  ESL pairs inside code heaps (ISA bytes alias the pattern), code immediates (imm32: 32-bit words at 2-aligned offsets of a code heap whose value is the low half
  of a VA in a moved segment; only judged in a moved job).
Relocation check (orig given): every word of ANY form in the original layout that names a moved segment must decode, at the same offset of the same segment at
its new VA, to the moved target; one that does not is 'unrelocated' and refuses the build unless excepted. imm32 is counted, never a refusal: round 14 D1
decoded Apple's driver heap through the MC layer and found no address immediate; its hits (the 2^40+0xa366 / 0xa504 / 0xb438 words of the 0x338000 pool and
thousands more for the large moved targets / heaps) are ISA bytes and instruction-boundary aliases, and the code heaps are staged unchanged.
A check of the new layout alone cannot judge "moved-from": form b reuses Apple's moved-from VAs for other segments (0x10000188000.. holds our heaps).

  vacheck.py <job.rpl> [--orig FORM-A.rpl --map VAMAP] [--except FILE] [--all]: checks a built container (its user block and every user block of its ABI blob);
  exit 1 on a refusal.
segs: dicts {gpu, size, kind, body, start}; recs: user blocks; orig: (segs, recs, mv) of the layout before the move, mv = {old segment VA: new VA}.
"""
import os, re, struct
import gen_replay as G
import extract_render as X

STRONG = ('rec-addr', 'esl', 'shdr', 'jmp', 'vdm6', 'ppf6', 'cfb')
_UB = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'win', 'gpu', 'agxumd', 'agx_user_block.h')


def user_addr_words():
    t = open(_UB).read().split('#define AGX_USER_ADDR_WORD_TABLE', 1)[1].split('\n#', 1)[0]
    w = [int(x, 16) for x in re.findall(r'(0x[0-9a-fA-F]+)\b', t)]
    n = int(re.search(r'AGX_USER_ADDR_WORD_COUNT\s+(\d+)', open(_UB).read()).group(1))
    if len(w) != n: raise SystemExit('%s: %d address words parsed, the header says %d' % (_UB, len(w), n))
    return set(w)


def _seg_of(segs, va):
    for i, s in enumerate(segs):
        if s['gpu'] <= va < s['gpu'] + s['size']: return i
    return None


def _get(form, b, o):
    """the address a word of `form` at offset o of b names (the decoders the relocation uses)"""
    if form in ('rec-addr', 'rec-q64', 'q64'): return struct.unpack_from('<Q', b, o)[0]
    if form in ('esl', 'heap-esl'): return X.esl_half(b[o:o + 8]) | X.esl_half(b[o + 8:o + 16]) << 32
    if form == 'shdr': return G.shdr_get(b, o)
    if form == 'jmp': return G.jmp_get(b, o)
    if form in ('vdm6', 'ppf6'): return G.vdm6_get(b, o)
    if form == 'sh4': return (struct.unpack_from('<Q', b, o)[0] & G.SH4_MASK) << 4
    if form in ('u32', 'imm32'): return struct.unpack_from('<I', b, o)[0]
    if form == 'cfb': return (1 << 40) + struct.unpack_from('<I', b, o)[0]
    raise ValueError(form)


def _words(segs, recs, lows=()):
    """(form, where, va, ref) of every address-form word; ref = ('rec', index, off) or ('seg', segment VA, offset in the segment)"""
    out = []
    aw = user_addr_words()
    for ri, rec in enumerate(recs):
        for o in range(0, len(rec) - 7, 8):
            v = struct.unpack_from('<Q', rec, o)[0]
            ref = ('rec', ri, o)
            if o in aw:
                if v: out.append(('rec-addr', 'rec%d+%x' % (ri, o), v, ref))
            elif o not in G.REC_NONPTR and X.is_ptr(v): out.append(('rec-q64', 'rec%d+%x' % (ri, o), v, ref))
    for s in segs:
        b, base, heap = s['body'], s['start'], s['kind'] == G.K_HEAP
        if not b: continue
        def add(form, o, va, s=s, base=base):
            out.append((form, '%x+%x' % (s['gpu'], base + o), va, ('seg', s['gpu'], base + o)))
        pairs = X.esl_pairs(b)
        for o, va in pairs: add('heap-esl' if heap else 'esl', o, va)
        if heap:
            for o in range(0, len(b) - 3, 2):
                v = struct.unpack_from('<I', b, o)[0]
                for lo, n, hi in lows:
                    if lo <= v < lo + n: add('imm32', o, hi | v)
            continue
        for o in range(0, len(b) - 7, 8):
            v = struct.unpack_from('<Q', b, o)[0]
            if (1 << 32) <= v < (1 << 41): add('q64', o, v)
        if s['kind'] == G.K_DATA:
            for o, va in G.shdr_sites(b): add('shdr', o, va)
            for o, va in G.jmp_sites(b): add('jmp', o, va)
            if not pairs:
                for o in range(0, len(b) - 7, 8):
                    v = (struct.unpack_from('<Q', b, o)[0] & G.SH4_MASK) << 4
                    if (1 << 40) <= v < (1 << 41) and not v & 0xff: add('sh4', o, v)
        if s['gpu'] < (1 << 32):
            for o, va in G.vdm6_sites(b): add('vdm6', o, va)
            for o, va, co, cva in G.ppf_sites(b): add('ppf6', o, va); add('cfb', co, cva)
            for o in range(0, len(b) - 7, 4):
                w, v = struct.unpack_from('<II', b, o)
                if w and not w & 0x3f and 0x10000 <= v < 0x1000000 and not v & 3: add('u32', o + 4, v)
    return out


def _moved_to(osegs, mv, va):
    """new VA of an original-layout VA, None when its segment did not move"""
    i = _seg_of(osegs, va)
    if i is None or osegs[i]['gpu'] not in mv: return None
    return mv[osegs[i]['gpu']] + va - osegs[i]['gpu']


def check(segs, recs, exceptions=None, orig=None):
    """findings (form, where, va, cls, exception reason or None), cls 'unstaged' (in the checked layout) or 'unrelocated' (orig given); counts per form
    [staged, unstaged, unrelocated]"""
    exceptions = exceptions or {}
    findings, counts = [], {}
    for form, where, va, _ in _words(segs, recs):
        c = counts.setdefault(form, [0, 0, 0])
        if _seg_of(segs, va) is None:
            c[1] += 1; findings.append((form, where, va, 'unstaged', exceptions.get((form, where))))
        else: c[0] += 1
    if orig:
        osegs, orecs, mv = orig
        lows = [(old & 0xffffffff, osegs[_seg_of(osegs, old)]['size'], old & ~0xffffffff) for old in mv if _seg_of(osegs, old) is not None]
        by = {s['gpu']: s for s in segs}
        for form, where, va, ref in _words(osegs, orecs, lows):
            want = _moved_to(osegs, mv, va)
            if want is None: continue
            if ref[0] == 'rec': b, o = (recs[ref[1]] if ref[1] < len(recs) else b''), ref[2]
            else:
                ns = by.get(mv.get(ref[1], ref[1]))
                b, o = ((bytes(ns['start']) + ns['body']).ljust(ns['size'], b'\0') if ns else b''), ref[2]
            try: got = _get(form, b, o)
            except (struct.error, IndexError): got = None
            if got != (want & 0xffffffff if form in ('imm32', 'u32') else want):
                counts.setdefault(form, [0, 0, 0])[2] += 1
                findings.append((form, where, va, 'unrelocated', exceptions.get((form, where))))
    return findings, counts


def refusals(findings):
    """the findings that refuse the build: strong forms naming no staged extent, any unrelocated word; excepted ones are not refusals"""
    return [f for f in findings if f[4] is None and f[0] != 'imm32' and (f[3] == 'unrelocated' or f[0] in STRONG)]


def report(findings, counts, brief=False):
    L = ['address check: ' + ', '.join('%s %d staged / %d unstaged / %d unrelocated' % (k, *v) for k, v in sorted(counts.items()))]
    for form, where, va, cls, why in findings:
        if brief and (form == 'imm32' or cls == 'unstaged' and form not in STRONG) and not why: continue
        L.append('  %-8s %-22s -> 0x%x %s%s%s' % (form, where, va, cls, ' (STRONG)' if form in STRONG else ' (weak)', ' excepted: ' + why if why else ''))
    return L


def load_rpl(path):
    """segments and user blocks (the container's + every ABI-blob record's) of an AGXRPL01 container"""
    d = open(path, 'rb').read()
    if d[:8] != b'AGXRPL01': raise SystemExit('%s: not an AGXRPL01 container' % path)
    _, _, nseg, _, ro, rl, so, _, _, abi, abil = struct.unpack_from('<11I', d, 8)
    segs = []
    for i in range(nseg):
        g, sz, do, dl, st, k, c = struct.unpack_from('<QIIIIII', d, so + 32 * i)
        segs.append(dict(gpu=g, size=sz, kind=k, start=st, body=d[do:do + dl] if dl else b'', call=c))
    recs = [d[ro:ro + rl]]
    if abil:
        b = d[abi:abi + abil]
        npass = struct.unpack_from('<I', b, 8)[0]
        for i in range(npass): recs.append(b[32 + i * (152 + 0x9d0) + 152:32 + (i + 1) * (152 + 0x9d0)])
    return segs, recs


def load_map(path):
    """{Apple segment VA: new VA} of a vamap"""
    out = {}
    for ln in open(path):
        f = ln.split('#')[0].split()
        if f: out[int(f[0], 0)] = int(f[1], 0)
    return out


def load_except(path):
    """lines `form where reason`"""
    ex = {}
    for ln in open(path):
        f = ln.split('#', 1)[0].split(None, 2)
        if len(f) == 3: ex[(f[0], f[1])] = f[2].strip()
    return ex


if __name__ == '__main__':
    import argparse, sys
    ap = argparse.ArgumentParser()
    ap.add_argument('rpl'); ap.add_argument('--orig'); ap.add_argument('--map'); ap.add_argument('--except', dest='exc'); ap.add_argument('--all', action='store_true')
    a = ap.parse_args()
    segs, recs = load_rpl(a.rpl)
    orig = None
    if a.orig:
        if not a.map: raise SystemExit('--orig needs --map')
        orig = load_rpl(a.orig) + (load_map(a.map),)
    f, c = check(segs, recs, load_except(a.exc) if a.exc else None, orig)
    bad = refusals(f)
    print('\n'.join(report(f, c, brief=not a.all)))
    print('%s: %s (%d refusal(s))' % (a.rpl, 'REFUSED' if bad else 'PASS', len(bad)))
    sys.exit(1 if bad else 0)

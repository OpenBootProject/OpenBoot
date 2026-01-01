#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Hybrid replay jobs between two one-record file jobs on the SAME extent set (P9HANG round 15: rpc_b00 = our blur, rpb2_1_dwm9lit = Apple's blur at our VAs).

  gen_hybrid.py <base.rpl> <donor.rpl> <outdir> <name> [--root FORM BASE_SITE DONOR_SITE]... [--rec OFF]... [--field OFF LEN]... [--keep DONOR_VA BASE_VA]...
                [--word VA DONOR_VA]... [--stop VA]...

The base job is copied; then
* --root FORM BASE_SITE DONOR_SITE (FORM ppf6 | cfb | vdm6 | esl | shdr | q64): the donor's pointer at DONOR_SITE names an object; that object and everything it
  reaches (its CLOSURE) is copied from the donor into the base and the base's pointer at BASE_SITE is redirected to the copy. --rec OFF: the same for the user
  block's 64-bit word at OFF (both the container's user block and the ABI blob's).
* closure walk (donor): an object starts at a pointer target and ends at the next object start of the donor (every strong-form target, user-block address word
  and q64 target of the donor: vacheck._words) or at the end of the segment's non-zero bytes. Inside an object the walk follows ESL pairs, shdr, jmp and (outside
  code heaps) q64 words in [2^32, 2^41) that name an extent (our uniform table holds the cbuffer address 0x100130000). It stops at a "shared" segment: one whose bytes are identical in base and donor (the pipeline heap, the targets, the source texture,
  untouched zero pools), and at --stop VA segments. A pointer into a shared segment is copied unchanged (both jobs name the same VA).
* placement (base): each copied object goes to the same VA as in the donor when those bytes are zero in the base and not yet claimed, else to the first zero run
  after the base segment's non-zero end (0x40-aligned), else in a --spill extent (a zero pool no word of either job names). Every pointer inside the copies that names a copied object is rewritten to the copy.
* --keep DONOR_VA BASE_VA: the donor object at DONOR_VA is NOT copied; pointers to it are aimed at the base's object at BASE_VA (finer splits).
* --len DONOR_VA N: the donor object that starts at DONOR_VA is N bytes (round 16: a stale pointer of the donor names a false object start inside its pixel shader, which
  cut the copy of that shader short in r2_frag).
* --field OFF LEN: bytes [OFF, OFF+LEN) of the ABI blob's render record (record head, 152 bytes; offsets from the record start) taken from the donor.
  --word VA DONOR_VA: the 32-bit word at VA of the base takes the donor's word at DONOR_VA (counts / flags that belong to a closure). --uword OFF: the user
  block's 64-bit word at OFF taken from the donor verbatim (no closure: a non-pointer field). --set VA VALUE: the base's 32-bit word at VA = VALUE (a donor
  word re-expressed at the base's layout, e.g. a relocated offset).
Outputs <name>.rpl/.crc/.exp/.rgba (exp / rgba of the base: same target) and <name>.txt: the roots, the copies, the rewritten pointers and every byte range that
differs from the base. vacheck refuses a strong-form word that names no staged extent; the extents never change (design b).
Inputs and outputs are capture / driver bytes: artifact directories only.
"""
import argparse, os, shutil, struct, sys, zlib
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_replay as G       # noqa: E402
import extract_render as X   # noqa: E402
import vacheck as V          # noqa: E402

HDR, USER, RECHEAD = 0x40, 0x9d0, 152


class Job:
    def __init__(self, path):
        d = open(path, 'rb').read()
        if d[:8] != b'AGXRPL01': raise SystemExit('%s: not AGXRPL01' % path)
        _, _, nseg, nrel, ro, rl, so, _, _, abi, abil = struct.unpack_from('<11I', d, 8)
        if nrel or rl != USER: raise SystemExit('%s: relocated one-record containers only' % path)
        self.segs = []
        for i in range(nseg):
            g, sz, do, dl, st, k, c = struct.unpack_from('<QIIIIII', d, so + 32 * i)
            m = bytearray(sz)
            if dl: m[st:st + dl] = d[do:do + dl]
            self.segs.append(dict(gpu=g, size=sz, kind=k, call=c, mem=m))
        self.user = bytearray(d[ro:ro + rl])
        self.blob = bytearray(d[abi:abi + abil])
        if struct.unpack_from('<I', self.blob, 8)[0] != 1: raise SystemExit('%s: one render record expected' % path)

    def seg(self, va):
        for s in self.segs:
            if s['gpu'] <= va < s['gpu'] + s['size']: return s, va - s['gpu']
        raise SystemExit('0x%x is in no extent' % va)

    def users(self):
        return (self.user, memoryview(self.blob)[32 + RECHEAD:32 + RECHEAD + USER])

    def plain_segs(self):
        out = []
        for s in self.segs:
            span = X.nonzero_span(bytes(s['mem']))
            st, en = span if span else (0, 0)
            kind = s['kind'] if s['kind'] == G.K_HEAP else (G.K_DATA if span else G.K_ZERO)
            out.append(dict(gpu=s['gpu'], size=s['size'], kind=kind, start=st, body=bytes(s['mem'][st:en]), call=s['call']))
        return out

    def write(self, path):
        segs = self.plain_segs()
        nseg = len(segs)
        seg_off = HDR + USER
        data = (seg_off + nseg * 32 + 15) & ~15
        parts, ents = [], []
        for s in segs:
            if s['body']: ents.append((data, len(s['body']), s['start'])); data += len(s['body'])
            else: ents.append((0, 0, 0))
        abi = (data + 7) & ~7
        out = bytearray(abi + len(self.blob))
        out[0:8] = b'AGXRPL01'
        struct.pack_into('<11I', out, 8, 1, 1, nseg, 0, HDR, USER, seg_off, seg_off + nseg * 32, len(out), abi, len(self.blob))
        out[HDR:HDR + USER] = self.user
        for i, (s, (do, dl, st)) in enumerate(zip(segs, ents)):
            struct.pack_into('<QIIIIII', out, seg_off + 32 * i, s['gpu'], s['size'], do, dl, st, s['kind'], s['call'])
            if dl: out[do:do + dl] = s['body']
        out[abi:] = self.blob
        open(path, 'wb').write(out)
        return bytes(out)


# ---- pointer forms: read / write at a VA of a job ----
def get(job, form, va):
    s, o = job.seg(va); m = s['mem']
    if form == 'q64': return struct.unpack_from('<Q', m, o)[0]
    if form == 'esl': return X.esl_half(bytes(m[o:o + 8])) | X.esl_half(bytes(m[o + 8:o + 16])) << 32
    if form == 'shdr': return G.shdr_get(m, o)
    if form == 'jmp': return G.jmp_get(m, o)
    if form in ('vdm6', 'ppf6'): return G.vdm6_get(m, o)
    if form == 'cfb': return (1 << 40) + struct.unpack_from('<I', m, o)[0]
    raise SystemExit('form %s' % form)


def put(job, form, va, new):
    s, o = job.seg(va); m = s['mem']
    if form == 'q64': struct.pack_into('<Q', m, o, new)
    elif form == 'esl': G.esl_set(m, o, new)
    elif form == 'shdr':
        if new & 0x3f: raise SystemExit('shdr target 0x%x not 64-aligned' % new)
        m[o] = (m[o] & 0x3f) | (new & 0xc0); m[o + 1] = (new >> 8) & 0xff; struct.pack_into('<I', m, o + 6, (new >> 16) & 0xffffffff)
    elif form == 'jmp': G.jmp_set(m, o, new)
    elif form in ('vdm6', 'ppf6'):
        if new & 0x3f: raise SystemExit('%s target 0x%x not 64-aligned' % (form, new))
        struct.pack_into('<I', m, o + 4, (struct.unpack_from('<I', m, o + 4)[0] & 0xf0000000) | (((new - (1 << 40)) >> 6) & 0x0fffffff))
    elif form == 'cfb': struct.pack_into('<I', m, o, new - (1 << 40))
    if get(job, form, va) != new: raise SystemExit('%s at 0x%x: wrote 0x%x, reads 0x%x' % (form, va, new, get(job, form, va)))


def _staged(job, va):
    return any(s['gpu'] <= va < s['gpu'] + s['size'] for s in job.segs)


def ptrs_in(job, va, n):
    """(form, site VA, target) of the pointers inside [va, va+n) of the donor"""
    s, o = job.seg(va)
    b = bytes(s['mem'][o:o + n])
    out = []
    if s['kind'] == G.K_HEAP: return out            # ISA: no data pointers (round 14 D1)
    for r, t in X.esl_pairs(b): out.append(('esl', va + r, t))
    for r, t in G.shdr_sites(b): out.append(('shdr', va + r, t))
    for r, t in G.jmp_sites(b): out.append(('jmp', va + r, t))
    esl_bytes = {x[1] - va + k for x in out for k in range(16 if x[0] == 'esl' else 10)}
    for r in range((-va) % 8, n - 7, 8):
        v = struct.unpack_from('<Q', b, r)[0]
        if (1 << 32) <= v < (1 << 41) and r not in esl_bytes and _staged(job, v): out.append(('q64', va + r, v))
    return out


class Transplant:
    def __init__(self, base, donor, stops, keep, spill=(), lens=None):
        self.base, self.donor, self.keep, self.spill, self.lens = base, donor, keep, list(spill), lens or {}
        self.shared = {s['gpu'] for s, t in zip(base.segs, donor.segs) if s['mem'] == t['mem']} | set(stops)
        if [s['gpu'] for s in base.segs] != [s['gpu'] for s in donor.segs] or [s['size'] for s in base.segs] != [s['size'] for s in donor.segs]:
            raise SystemExit('base and donor must have the same extents')
        starts = set()
        for form, _, t, _ in V._words(donor.plain_segs(), list(donor.users())):
            if form in V.STRONG or form in ('q64', 'rec-q64'): starts.add(t)
        self.starts = starts
        self.copies = {}          # donor object VA -> (base VA, len)
        self.claimed = []         # (base VA, len)
        self.log = []

    def is_shared(self, va):
        return self.donor.seg(va)[0]['gpu'] in self.shared

    def obj_of(self, t):
        """the copied object holding donor VA t, or None"""
        for d, (b, n) in self.copies.items():
            if d <= t < d + n: return d
        return None

    def extent(self, va):
        s, o = self.donor.seg(va)
        span = X.nonzero_span(bytes(s['mem']))
        end = s['gpu'] + ((span[1] + 15) & ~15 if span else 0)
        nxt = min([x for x in self.starts if va < x < s['gpu'] + s['size']] + [max(end, va + 16)])
        return nxt - va

    def place(self, va, n):
        bs, bo = self.base.seg(va)
        m = bs['mem']
        def free(o):
            return o + n <= bs['size'] and not any(m[o:o + n]) and not any(c < bs['gpu'] + o + n and bs['gpu'] + o < c + k for c, k in self.claimed)
        if free(bo): return va
        span = X.nonzero_span(bytes(m))
        o = ((span[1] if span else 0) + 0x3f) & ~0x3f
        while o + n <= bs['size']:
            if free(o): return bs['gpu'] + o
            o += 0x40
        for sp in self.spill:              # --spill: a zero extent no word of either job names (round 15: 0x10000360000..0x10000398000)
            ss, _ = self.base.seg(sp)
            o = 0
            while o + n <= ss['size']:
                if not any(ss['mem'][o:o + n]) and not any(c < ss['gpu'] + o + n and ss['gpu'] + o < c + k for c, k in self.claimed): return ss['gpu'] + o
                o += 0x40
        raise SystemExit('no free 0x%x bytes in base segment 0x%x (or a spill extent) for donor object 0x%x' % (n, bs['gpu'], va))

    def take(self, t):
        """donor VA t -> base VA (copying t's object and its closure)"""
        for d, b in self.keep.items():
            if d == t: return b
        if self.is_shared(t): return t
        d = self.obj_of(t)
        if d is None:
            d, n = t, self.lens.get(t) or self.extent(t)
            nb = self.place(d, n)
            self.copies[d] = (nb, n); self.claimed.append((nb, n))
            ds, do = self.donor.seg(d); bs, bo = self.base.seg(nb)
            bs['mem'][bo:bo + n] = ds['mem'][do:do + n]
            self.log.append('copy %x+%x -> %x (%s)' % (d, n, nb, 'same VA' if nb == d else 'moved'))
            for form, site, tt in ptrs_in(self.donor, d, n):
                nt = self.take(tt)
                nsite = nb + site - d
                if nt != tt or get(self.base, form, nsite) != tt:
                    put(self.base, form, nsite, nt)
                    self.log.append('  ptr %s %x -> %x' % (form, nsite, nt))
        nb, _ = self.copies[d]
        return nb + t - d


def diff(base0, job):
    L = []
    for a, b in zip(base0.segs, job.segs):
        if a['mem'] == b['mem']: continue
        rs, i, m0, m1 = [], 0, a['mem'], b['mem']
        idx = [k for k in range(len(m0)) if m0[k] != m1[k]]
        for k in idx:
            if rs and k <= rs[-1][1] + 8: rs[-1][1] = k
            else: rs.append([k, k])
        L.append('  seg %x: %d bytes differ in %s' % (a['gpu'], len(idx), ' '.join('+%x..+%x' % (x, y) for x, y in rs[:24]) + (' ...' if len(rs) > 24 else '')))
    for nm, x, y in (('user block', base0.user, job.user), ('ABI blob', base0.blob, job.blob)):
        idx = [k for k in range(len(x)) if x[k] != y[k]]
        if idx: L.append('  %s: %d bytes differ at %s' % (nm, len(idx), ' '.join('+%x' % k for k in idx[:40])))
    return L


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base'); ap.add_argument('donor'); ap.add_argument('outdir'); ap.add_argument('name')
    ap.add_argument('--root', nargs=3, action='append', default=[], metavar=('FORM', 'BASE_SITE', 'DONOR_SITE'))
    ap.add_argument('--rec', action='append', default=[]); ap.add_argument('--uword', action='append', default=[])
    ap.add_argument('--field', nargs=2, action='append', default=[]); ap.add_argument('--word', nargs=2, action='append', default=[])
    ap.add_argument('--keep', nargs=2, action='append', default=[]); ap.add_argument('--stop', action='append', default=[])
    ap.add_argument('--set', nargs=2, action='append', default=[], metavar=('VA', 'VALUE'))
    ap.add_argument('--len', nargs=2, action='append', default=[], metavar=('DONOR_VA', 'N'))
    ap.add_argument('--spill', action='append', default=[], help='zero extent (named by neither job) for objects that do not fit in their own segment')
    ap.add_argument('--note', default='')
    a = ap.parse_args()
    I = lambda x: int(x, 0)
    base0, base, donor = Job(a.base), Job(a.base), Job(a.donor)
    T = Transplant(base, donor, [I(x) for x in a.stop], {I(d): I(b) for d, b in a.keep}, [I(x) for x in a.spill], {I(d): I(n) for d, n in a.len})
    L = ['%s: base %s, donor %s%s' % (a.name, os.path.basename(a.base), os.path.basename(a.donor), (' (' + a.note + ')') if a.note else '')]
    for form, bsite, dsite in a.root:
        t = get(donor, form, I(dsite)); nt = T.take(t)
        put(base, form, I(bsite), nt)
        L.append('root %s base %s <- donor %s: donor 0x%x -> 0x%x' % (form, bsite, dsite, t, nt))
    for off in a.rec:
        o = I(off); t = struct.unpack_from('<Q', donor.user, o)[0]; nt = T.take(t)
        for u in base.users(): struct.pack_into('<Q', u, o, nt)
        L.append('root user +%x: donor 0x%x -> 0x%x' % (o, t, nt))
    for off in a.uword:
        o = I(off); v = struct.unpack_from('<Q', donor.user, o)[0]
        for u in base.users(): struct.pack_into('<Q', u, o, v)
        L.append('user +%x <- donor 0x%x (verbatim)' % (o, v))
    for off, n in a.field:
        o, n = 32 + I(off), I(n)
        base.blob[o:o + n] = donor.blob[o:o + n]
        L.append('ABI record +%x..+%x <- donor %s' % (I(off), I(off) + n, donor.blob[o:o + n].hex()))
    for va, dva in a.word:
        bs, bo = base.seg(I(va)); ds, do = donor.seg(I(dva))
        bs['mem'][bo:bo + 4] = ds['mem'][do:do + 4]
        L.append('word %s <- donor %s = %08x' % (va, dva, struct.unpack_from('<I', ds['mem'], do)[0]))
    for va, v in a.set:
        bs, bo = base.seg(I(va)); struct.pack_into('<I', bs['mem'], bo, I(v))
        L.append('word %s = %s (set)' % (va, v))
    L += T.log
    f, c = V.check(base.plain_segs(), list(base.users()))
    bad = V.refusals(f)
    L += V.report(f, c, brief=True)
    if bad:
        print('\n'.join(L)); raise SystemExit('%d strong-form word(s) name no staged extent: not built' % len(bad))
    L.append('differs from the base:')
    L += diff(base0, base)
    os.makedirs(a.outdir, exist_ok=True)
    out = os.path.join(a.outdir, a.name)
    rpl = base.write(out + '.rpl')
    open(out + '.crc', 'w').write('%08x\n' % (zlib.crc32(rpl) & 0xffffffff))
    for ext in ('exp', 'rgba'): shutil.copyfile(a.base[:-4] + '.' + ext, out + '.' + ext)
    L.insert(1, 'container %d bytes, crc %08x' % (len(rpl), zlib.crc32(rpl) & 0xffffffff))
    open(out + '.txt', 'w').write('\n'.join(L) + '\n')
    print('\n'.join(L))


if __name__ == '__main__':
    main()

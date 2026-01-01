#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen capture loader: read-only access to one obcap scene directory (macOS 27.3, Apple M5 Pro captures).

Adapted from tools/agxcap/extract_render.py (class Cap, records) and recipe_scan.py (roles, sym); self-contained, standard library only.
This is the only module that knows the capture directory format.

Scene directory (see tools/agxcap/SESSION*.md, calls.log):
  call*-sel9.{in,out}.bin   IOGPU resource create: out words (gpu va, cpu va, ..., size at word 5); cpu va 0 = sub-allocation of a parent
  d000/iokit-<cpu>-<size>.bin   memory dump "before-trap4" (taken before the submit; this is what `read` serves)
  d001/                         memory dump "after-complete" (after the GPU finished; only regions that were dumped; `read_after`)
  Corpus 1 (scenes) has d000 only; corpora 2 and 3 have d000 and d001 (calls.log lines "DUMP d000 before-trap4", "DUMP d001 after-complete").

Pass records: ONE command per pass in the IOGPU kernel-command pool inside the d000 dump:
  u32 0x10000, u32 S ; header 0xc0 bytes ; user block (usz = 0x9d0 render, 0x490 fast, 0x1460 render-big) ; trailer S-8-0xc0-usz bytes
  (u32 at cmd+0xa4 = usz).  Records are returned in cpu-address order (the order of the existing tools; submit order is NOT established).

Roles (as recipe_scan.py): pass-local pool allocations (sel9 allocations after the last non-sel9 call before `arm-commit`, heap excluded) with a CPU
mapping, low (< 2^32) in VA order L0.., data heap in VA order D0..; RTk = render-target allocation k named by the trailer of the LAST record;
any other allocation: X<gpu va hex> (data heap) or XL<gpu va hex> (low).
"""
import os, re, glob, struct, mmap, bisect, collections

HDR = 0xc0
PAGE = 0x1000
DH = 1 << 40
USZ_KINDS = {0x9d0: 'render', 0x490: 'fast', 0x1460: 'render-big'}
COMPUTE_KINDS = {0x268: 'compute'}   # compute / blit command (CDM): user[0] = CDM control stream VA, user[12] = its end (g5_rtv_genmips, g6_cs_*, g6_genmips_*)

Alloc = collections.namedtuple('Alloc', 'gpu size call cpu is_pool role')
Record = collections.namedtuple('Record', 'index kind cpu S header user trailer rts')


class Cap:
    """memory image of one dump set: regions (cpu address -> file) and the GPU<->CPU map from the sel9 outputs"""
    def __init__(s, d, dumps=('d000',)):
        s.d = d
        s.reg = {}
        for dd in dumps:
            for f in sorted(glob.glob(os.path.join(d, dd, 'iokit-*.bin'))):
                s.reg[int(os.path.basename(f).split('-')[1], 16)] = f
        s.starts = sorted(s.reg)
        s.sizes = {a: os.path.getsize(s.reg[a]) for a in s.reg}
        s.mm = {}
        s.allocs = []      # (gpu, cpu, size, call, in-words) with cpu != 0
        s.subs = []        # sub-allocations (cpu == 0)
        for f in sorted(glob.glob(os.path.join(d, 'call*-sel9.out.bin'))):
            with open(f, 'rb') as fh: b = fh.read()
            if len(b) < 88: continue
            w = struct.unpack('<11Q', b[:88])
            n = int(os.path.basename(f)[4:8])
            (s.allocs if w[1] else s.subs).append((w[0], w[1], w[5], n, ()))
        s.allocs.sort()

    def close(s):
        for m in s.mm.values(): m.close()
        s.mm = {}

    def _mm(s, a):
        if a not in s.mm:
            with open(s.reg[a], 'rb') as fd:
                s.mm[a] = mmap.mmap(fd.fileno(), 0, access=mmap.ACCESS_READ)
        return s.mm[a]

    def cread(s, c, n):
        i = bisect.bisect_right(s.starts, c) - 1
        if i < 0: return None
        a = s.starts[i]
        if c >= a + s.sizes[a]: return None
        return bytes(s._mm(a)[c - a:min(c - a + n, s.sizes[a])])

    def g2a(s, g):
        for a in s.allocs:
            if a[0] <= g < a[0] + a[2]: return a

    def gread(s, g, n):
        a = s.g2a(g)
        if not a: return None
        return s.cread(a[1] + g - a[0], min(n, a[0] + a[2] - g))

    def pool_calls(s):
        last = -1
        try:
            with open(os.path.join(s.d, 'calls.log')) as fh: lines = fh.read().splitlines()
        except OSError: return set()
        for l in lines:
            if l.startswith('MARK arm-commit') or re.match(r'#\d+ Trap[0-6] ', l): break
            m = re.match(r'#(\d+) (\S+) conn=\d+ sel=(\d+)', l)
            if m and m.group(3) != '9': last = int(m.group(1))
        return set(a[3] for a in s.allocs + s.subs if a[3] > last and not s.is_heap(a))

    def is_heap(s, a):
        """pipeline code heap: large (>= 0x30000) and at least 3/4 of its pages nonzero"""
        if a[2] < 0x30000: return False
        b = s.cread(a[1], a[2]) or b''
        pages = [b[o:o + 0x1000] for o in range(0, len(b), 0x1000)]
        return bool(pages) and sum(1 for p in pages if any(p)) * 4 >= len(pages) * 3

    def records(s, kinds=None):
        """every {0x10000, S} command with the 0xc0 header whose u32 at cmd+0xa4 is a known user-block size (kinds: usz -> kind, default the render
        kinds; COMPUTE_KINDS for the compute / blit commands)"""
        kinds = USZ_KINDS if kinds is None else kinds
        out = []
        pat = struct.pack('<I', 0x10000)
        for a in s.starts:
            m = s._mm(a)
            i = m.find(pat)
            while i >= 0:
                if i % 4 == 0 and i + 8 <= len(m):
                    S = struct.unpack_from('<I', m, i + 4)[0]
                    if 0x200 <= S <= 0x4000 and i + S <= len(m) and i + 0xa8 <= len(m):
                        usz = struct.unpack_from('<I', m, i + 0xa4)[0]
                        if usz in kinds and S >= 8 + HDR + usz:
                            out.append(dict(cpu=a + i, S=S, usz=usz, kind=kinds[usz],
                                            hdr=bytes(m[i + 8:i + 8 + HDR]), rec=bytes(m[i + 8 + HDR:i + 8 + HDR + usz]),
                                            tail=bytes(m[i + 8 + HDR + usz:i + S])))
                i = m.find(pat, i + 1)
        out.sort(key=lambda r: r['cpu'])
        return out


def _rts(tail):
    """render targets named by the trailer: (va, slot id, bpp, format) per target (trailer word 1 = count, then 24-byte entries from +16)"""
    rts = []
    n = struct.unpack_from('<I', tail, 4)[0] if len(tail) >= 8 else 0
    for k in range(min(n, 64)):
        o = 16 + 24 * k
        if o + 24 > len(tail): break
        lo, hi, sid, bpp, _c, fmt = struct.unpack_from('<6I', tail, o)
        rts.append((lo | hi << 32, sid, bpp, fmt))
    return rts


class Scene:
    def __init__(s, path, pass_index=0):
        """pass_index k > 0 (G3DEC section 0): the k-th armed commit of a two-pass capture (g3_ms4_ls, g3_ms4_lr, g3_rgba8_l_c, g3_rgba8_l_d32_ls).  d00(2k) holds only the regions that changed, so the
        capture view is d000 overlaid by d00(2k) (Cap: a later dump of the same CPU start replaces the earlier) and the 'after' view d001 overlaid by d00(2k+1); pass_index 0 = the setup pass as before"""
        s.path = path.rstrip('/')
        s.name = os.path.basename(s.path)
        s.corpus = None
        before = ('d000',) if not pass_index else ('d000', 'd%03d' % (2 * pass_index))
        after = ('d001',) if not pass_index else ('d001', 'd%03d' % (2 * pass_index + 1))
        s.cap = Cap(s.path, before)
        s.cap_after = Cap(s.path, after) if os.path.isdir(os.path.join(s.path, after[-1])) else None
        s.records = []
        for i, r in enumerate(s.cap.records()):
            s.records.append(Record(i, r['kind'], r['cpu'], r['S'], r['hdr'], r['rec'], r['tail'], _rts(r['tail'])))
        pool = s.cap.pool_calls()
        s.roles = {}       # alloc gpu base -> role name
        low = sorted(a for a in s.cap.allocs if a[3] in pool and a[0] < (1 << 32))
        high = sorted(a for a in s.cap.allocs if a[3] in pool and a[0] >= (1 << 32))
        for i, a in enumerate(low): s.roles[a[0]] = 'L%d' % i
        for i, a in enumerate(high): s.roles[a[0]] = 'D%d' % i
        s._pool_bases = set(s.roles)
        if s.records:
            # RTk = the k-th render target of the trailer.  The trailer can also list the VISIBILITY buffer (r3_occl_*: entry 0, unk_010 = 15, user word +0x6c0): that
            # allocation (it can be the data-heap allocation that also holds the vertex buffer) is named VIS0 and does not take an RT number, so the render targets
            # keep their own numbers (m1-review finding 24)
            vis = struct.unpack_from('<Q', s.records[-1].user, 0x6c0)[0] if len(s.records[-1].user) >= 0x6c8 else 0
            k = 0
            for (va, sid, bpp, fmt) in s.records[-1].rts:
                a = s.cap.g2a(va)
                if vis and va == vis:
                    if a and a[0] not in s.roles: s.roles[a[0]] = 'VIS0'
                    continue
                if a and a[0] not in s.roles: s.roles[a[0]] = 'RT%d' % k
                k += 1
        s.allocs = []
        for a in s.cap.allocs:
            nm = s.roles.get(a[0]) or ('X%x' % a[0] if a[0] >= DH else 'XL%x' % a[0])
            s.allocs.append(Alloc(a[0], a[2], a[3], a[1], a[0] in s._pool_bases, nm))
        s._byrole = {a.role: a for a in s.allocs}

    def close(s):
        s.cap.close()
        if s.cap_after: s.cap_after.close()

    def alloc_at(s, va):
        a = s.cap.g2a(va)
        return s._byrole.get(s.roles.get(a[0]) or ('X%x' % a[0] if a[0] >= DH else 'XL%x' % a[0])) if a else None

    def read(s, va, n):
        """n bytes at GPU VA from the before-pass dump (may be shorter at the end of an allocation); None if unmapped"""
        return s.cap.gread(va, n)

    def read_after(s, va, n):
        """same from the after-complete dump; None if no d001 dump or the region was not dumped there"""
        return s.cap_after.gread(va, n) if s.cap_after else None

    def sym(s, va):
        """(role, offset) of a GPU VA or None"""
        a = s.alloc_at(va)
        return (a.role, va - a.gpu) if a else None

    def symbolize(s, va):
        """THE symbolisation policy of every decoder (stream, user block, descriptors): the (role, offset) of the allocation that holds an ADDRESS-TYPED field's value.
        Decoders call it only for fields declared as addresses, so small integers in plain fields are never addresses; an address-typed field in the low heap
        (VA below 0x10000, e.g. the VA-0 table at 0x1c0) IS symbolised; 0 is a null pointer, never a symbol"""
        return None if va == 0 else s.sym(va)

    def sym_str(s, va):
        y = s.sym(va)
        return '%s+%x' % y if y else None

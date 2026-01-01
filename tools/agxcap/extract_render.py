#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Render-capture analysis for the obcap_scenes captures (macOS 27.3, Apple M5 Pro).

Finds the user-side submit record in the memory dumps, decodes it, and follows its pointers to the user-driver objects (VDM control
stream, state blocks, ESL programs, attachment descriptors, ...). Output per scene: render-summary.txt and render-objects/.

WHERE THE RECORD REALLY IS (checked against the 2026-11-19 data, all render scenes):
  The record is NOT in the Trap4 argument blocks (param*.bin are only the submit descriptor: scalar args plus pointers to user-memory
  command buffers). It sits in the IOGPU kernel-command pool (an IOConnectMapMemory region, a 16 KiB page in the d000 dump taken
  "before-trap4"), as ONE command per pass, at an address that is 4 mod 8:
      u32 0x10000 , u32 S                      command type and size (S counts these 8 bytes too)
      hdr  0xc0 bytes                          stream-hardware header (cmd+0x88 u32 = 4, cmd+0x98 u32 = 0x18, cmd+0xa4 u32 = size of rec, cmd+0xa8 u32 = 1, ...; offsets counted from the {0x10000,S} word)
      rec  usz bytes                           the user block the kext copies (usz = 0x9d0 render, 0x490 fast); rec+8n = TA user word n
      tail S-8-0xc0-usz bytes                  trailer: 0x28 for a plain pass (S = 0xac0), 0x40 with 4x MSAA (S = 0xad8); the earlier static note had S = 0xc8 + usz
  and the u32 at cmd+0xa4 = usz. The old finder looked for S in {0xa98, 0x558, 0x1528}
  and only for 8-aligned positions through a gpu map built from the sel9 outputs, so it never matched (recs=0).

GPU VAs: the sel9 outputs (IOGPU resource create) give (gpu va, cpu va, size) of every allocation; a sub-allocation has cpu 0 and lies
inside a parent that has one. Two VA heaps: the "data heap" 0x100_xxxxxxxx (1<<40 base: descriptors, programs, pools) and a low heap
0x18000.. (VDM control stream, state blocks, context-switch memory).

usage: extract_render.py <capdir>           writes <capdir>/render-summary.txt, render-objects/ (and compute-summary.txt for compute / blit commands: extract.py)
"""
import sys, os, re, glob, struct, mmap, bisect, collections

HDR = 0xc0
PAGE = 0x1000
USZ_KINDS = {0x9d0: 'render', 0x490: 'fast', 0x1460: 'render-big'}

# rec offset -> (width, name). user[n] = rec+8n; the 3D "common" record starts at rec+0x2d0 (C_x = rec+0x2d0+x).
NAMES = {
    0x000: (8, 'U0 user[0] VDM control stream start VA (low heap)'),
    0x010: (8, 'U2 user[2]'), 0x018: (8, 'U3 user[3]'),
    0x060: (8, 'U0C user[0xc] context-switch/resume state VA'),
    0x068: (8, 'U0D user[0xd] context-switch second VA (same allocation, lower)'),
    0x0a0: (8, 'U14 user[0x14]'),
    0x0b8: (8, 'U17 user[0x17] four u16 (reg 0x1c050)'),
    0x0c0: (8, 'U18 user[0x18] u16 (reg 0x1c060)'),
    0x140: (8, 'user[0x28]'), 0x148: (8, 'user[0x29]'), 0x150: (8, 'user[0x2a]'), 0x168: (8, 'U2D user[0x2d] (reg 0xd498)'),
    0x180: (8, 'user[0x30]'),
    0x1f0: (8, 'U3E user[0x3e] depth plane'), 0x1f8: (8, 'U3F user[0x3f]'), 0x200: (8, 'U40 user[0x40]'), 0x208: (8, 'U41 user[0x41]'),
    0x210: (8, 'U42 user[0x42]'), 0x220: (8, 'U44 user[0x44]'),
    0x228: (8, 'U45 user[0x45] 64-aligned base VA of the context-switch allocation'),
    0x230: (8, 'U46 user[0x46] low u32 = 1'),
    0x238: (8, 'U47 user[0x47] (reg 0x101e0 & 0x7f)'),
    0x240: (8, 'flag bytes'), 0x248: (8, 'flag / u16 0x100, slot id 0 (-1 unused)'), 0x250: (8, 'slot ids (-1 unused)'),
    0x258: (8, 'U4B user[0x4b]'),
    0x280: (8, 'U50 user[0x50] (reg 0x1a098)'), 0x288: (8, 'U51 user[0x51]'), 0x290: (8, 'U52 user[0x52]'),
    0x298: (8, 'U53 user[0x53]'), 0x2a0: (8, 'U54 user[0x54]'), 0x2a8: (8, 'U55 user[0x55]'), 0x2b0: (8, 'U56 user[0x56]'),
    0x2b8: (8, 'user[0x57] = 8<<32'),
    0x370: (8, 'C_A0 common+0xa0'), 0x378: (8, 'C_A8 common+0xa8'),
    0x390: (8, 'C_C0 common+0xc0 end-of-tile args A word 1'), 0x398: (8, 'C_C8 common+0xc8 end-of-tile args A: VA of EOT ESL block A'),
    0x3a0: (8, 'C_D0 common+0xd0 end-of-tile args B word 1'), 0x3a8: (8, 'C_D8 common+0xd8 end-of-tile args B: VA of EOT ESL block B'),
    0x3b0: (8, 'common+0xe0 scissor array base VA (Device::getScissorBuffer)'), 0x3b8: (8, 'common+0xe8 depth-bias array base VA'),
    0x488: (8, 'C_1B8 common+0x1b8'),
    0x490: (8, 'C_1C0 common+0x1c0 (reg 0x15020) constant'), 0x498: (8, 'C_1C8 common+0x1c8 four u16 (reg 0x15210)'),
    0x4a0: (8, 'C_1D0 common+0x1d0'), 0x4a8: (8, 'C_1D8 common+0x1d8 context-switch data VA (reg 0x16460)'),
    0x578: (8, 'C_2A8 common+0x2a8 (reg 0xd490)'),
    0x638: (8, 'C_368 common+0x368 u32'),
    0x640: (8, 'flag bytes (3D copy of +0x240)'),
    0x658: (8, 'slot ids (3D copy)'), 0x660: (8, 'slot ids (3D copy)'),
    0x6a8: (8, '8<<32 (3D copy of user[0x57])'),
    0x6c0: (8, 'X_4F0 43-bit VA of a device object (reg 0x15310)'),
    0x708: (8, 'EOT args A copy (partial render) word 1'), 0x710: (8, 'EOT args A copy: VA'),
    0x718: (8, 'EOT args B copy word 1'), 0x720: (8, 'EOT args B copy: VA'),
    0x7e8: (8, 'X_4F8 depth/stencil load address (128-aligned)'), 0x7f0: (8, 'X_500'), 0x7f8: (8, 'X_508'),
    0x808: (8, 'u32 0x1c (= U47 copy)'), 0x810: (8, 'IOGPU resource id word (0x600550f8) + flags'),
    0x818: (8, 'u32 -1 flags'),
    0x840: (8, 'two u32 0x40 (target size 64x64)'), 0x848: (8, 'u32 1, u32 8'), 0x850: (8, 'u32 8'),
    0x888: (8, 'u32 8'), 0x890: (8, 'two u32 0x20 (tile 32x32)'), 0x898: (8, 'u32 1'), 0x8b0: (8, 'u32 1'),
}
KNOWN_VA_LOW = 0x10000     # smaller values are never treated as an address


class Cap:
    """memory image of a capture: regions (cpu address -> file) and the GPU<->CPU map from the sel9 outputs"""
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
            b = open(f, 'rb').read()
            if len(b) < 88: continue
            w = struct.unpack('<11Q', b[:88])
            n = int(os.path.basename(f)[4:8])
            inf = f.replace('.out.', '.in.')
            iw = struct.unpack('<%dQ' % (os.path.getsize(inf) // 8), open(inf, 'rb').read()) if os.path.exists(inf) else ()
            (s.allocs if w[1] else s.subs).append((w[0], w[1], w[5], n, iw))
        s.allocs.sort()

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
        """GPU VA -> allocation tuple (gpu, cpu, size, call, in) or None"""
        for a in s.allocs:
            if a[0] <= g < a[0] + a[2]: return a

    def gread(s, g, n):
        a = s.g2a(g)
        if not a: return None
        return s.cread(a[1] + g - a[0], min(n, a[0] + a[2] - g))

    def pool_calls(s):
        """call numbers of the pass-local pool allocations: the sel9 allocations after the last non-sel9 call before `arm-commit`
        (command-buffer / encoder creation); everything the encoder allocates for the pass: stream, state, descriptor, ESL pools, arrays"""
        last = -1
        try: lines = open(os.path.join(s.d, 'calls.log')).read().splitlines()
        except OSError: return set()
        seq = None
        for l in lines:
            if l.startswith('MARK arm-commit') or re.match(r'#\d+ Trap[0-6] ', l): break
            m = re.match(r'#(\d+) (\S+) conn=\d+ sel=(\d+)', l)
            if m and m.group(3) != '9': last = int(m.group(1))
        return set(a[3] for a in s.allocs + s.subs if a[3] > last and not s.is_heap(a))

    def is_heap(s, a):
        """the pipeline code heap (0x70000 bytes at 0x100_00090000, 0x3c000 in the MSAA scenes; byte-identical across scenes with the same library, holds the
        compiled shaders of the scene library): large and almost fully nonzero. Not pass-local, replayed only through edges."""
        if a[2] < 0x30000: return False
        b = s.cread(a[1], a[2]) or b''
        pages = [b[o:o + 0x1000] for o in range(0, len(b), 0x1000)]
        return bool(pages) and sum(1 for p in pages if any(p)) * 4 >= len(pages) * 3

    def records(s):
        """every {0x10000, S} command with the 0xc0 header whose u32 at cmd+0xa4 is a known user-block size; returns dicts"""
        out = []
        pat = struct.pack('<I', 0x10000)
        for a in s.starts:
            m = s._mm(a)
            i = m.find(pat)
            while i >= 0:
                if i % 4 == 0 and i + 8 <= len(m):
                    S = struct.unpack_from('<I', m, i + 4)[0]
                    if 0x200 <= S <= 0x4000 and i + S <= len(m):
                        usz = struct.unpack_from('<I', m, i + 0xa4)[0]   # cmd+0xa4 = size of the user block
                        if usz in USZ_KINDS and S >= 8 + HDR + usz:
                            out.append(dict(cpu=a + i, S=S, usz=usz, kind=USZ_KINDS[usz],
                                            hdr=bytes(m[i + 8:i + 8 + HDR]), rec=bytes(m[i + 8 + HDR:i + 8 + HDR + usz]),
                                            tail=bytes(m[i + 8 + HDR + usz:i + S])))
                i = m.find(pat, i + 1)
        out.sort(key=lambda r: r['cpu'])
        return out


# ---- ESL absolute-VA pair (esl_va.py): two 8-byte LoadImmediate32 {op, b1, b2, b3, data le32}, op low nibble 0xc, second op = first + 0x10,
#      b1 bit 7 set, b2 & 0x3f == 2 (0x42 seen too), b3 even. Half v: v[6:0]=b1&0x7f, v[10:7]=data[4:1], v[12:11]=data[11:10], v[24:13]=data[27:16], v[31:25]=b3>>1.
def esl_half(b):
    d = struct.unpack_from('<I', b, 4)[0]
    return (b[1] & 0x7f) | ((d >> 1) & 0xf) << 7 | ((d >> 10) & 3) << 11 | ((d >> 16) & 0xfff) << 13 | (b[3] >> 1) << 25

def esl_encode_half(v, like):
    """8 bytes encoding the 32-bit half v, keeping op and b2 of `like`"""
    b1 = 0x80 | (v & 0x7f)
    b3 = (v >> 24) & 0xfe
    d = ((v >> 7) & 0xf) << 1 | ((v >> 11) & 3) << 10 | ((v >> 13) & 0xfff) << 16
    return bytes([like[0], b1, like[2], b3]) + struct.pack('<I', d)

def esl_pairs(buf):
    """(offset, va) of every ESL absolute-VA pair at 4-aligned offsets"""
    out = []
    for o in range(0, len(buf) - 15, 4):
        a, b = buf[o:o + 8], buf[o + 8:o + 16]
        # second register = first + 1; register = op bits 7:4 | b2 bits 7:6 << 4 (R15 = op 0xfc b2 0x02, R16 = op 0x0c b2 0x42: the pair at the end-of-tile
        # program +0x10 that loads the driver table, missed before 2026-11-20 by the old test `second op == first op + 0x10`)
        if a[0] & 0xf != 0xc or b[0] & 0xf != 0xc or not (a[1] & 0x80 and b[1] & 0x80): continue
        if ((b[0] >> 4) | (b[2] >> 6) << 4) != ((a[0] >> 4) | (a[2] >> 6) << 4) + 1: continue
        if (a[2] & 0x3f) != 2 or (b[2] & 0x3f) != 2 or a[3] & 1 or b[3] & 1: continue
        out.append((o, esl_half(a) | esl_half(b) << 32))
    return out


def is_ptr(v):
    return KNOWN_VA_LOW <= v < (1 << 41)


def nonzero_span(b):
    """(first, last_exclusive) of the nonzero part at 16-byte granularity, or None"""
    lo = None; hi = 0
    for o in range(0, len(b), 16):
        if any(b[o:o + 16]):
            if lo is None: lo = o
            hi = o + 16
    return None if lo is None else (lo, hi)


def closure(cap, rec):
    """Pages reachable from the record. Edges: u64 VA fields of the record, then in each reached page u64 aligned VAs in the data heap,
    ESL absolute-VA pairs, and (low-heap pages reached from the record or by 32-bit edges) u32 low-heap VAs.
    Returns (pages {page va: (call, kind)}, edges [(source, kind, target va, call)])."""
    pages = {}
    edges = []
    work = []
    def add(va, src, kind):
        a = cap.g2a(va)
        if not a: return
        pv = va & ~(PAGE - 1)
        edges.append((src, kind, va, a[3]))
        if pv not in pages:
            pages[pv] = (a[3], kind)
            work.append(pv)
    for o in range(0, len(rec) - 7, 8):
        v = struct.unpack_from('<Q', rec, o)[0]
        if is_ptr(v): add(v, 'rec+%x' % o, 'rec')
    while work:
        pv = work.pop()
        kind = pages[pv][1]
        b = cap.gread(pv, PAGE)
        if not b or len(b) < PAGE: continue
        for o, va in esl_pairs(b): add(va, '%x+%x' % (pv, o), 'esl')
        for o in range(0, PAGE - 7, 8):
            v = struct.unpack_from('<Q', b, o)[0]
            if (1 << 40) <= v < (1 << 41): add(v, '%x+%x' % (pv, o), 'q64')
        if kind in ('rec', 'u32') and pv < (1 << 32):      # low-heap pages (stream, state): 32-bit address words
            for o in range(0, PAGE - 3, 4):
                v = struct.unpack_from('<I', b, o)[0]
                if 0x10000 <= v < 0x1000000:
                    a = cap.g2a(v)
                    if a and a[0] < (1 << 32): add(v, '%x+%x' % (pv, o), 'u32')
    return pages, edges


def fmt_hex(b, base, maxlines=64):
    lines = []
    for o in range(0, len(b), 16):
        if any(b[o:o + 16]):
            lines.append('    %08x %s' % (base + o, b[o:o + 16].hex(' ')))
            if len(lines) >= maxlines: lines.append('    ...'); break
    return lines


def compute_summary(d):
    """compute / blit commands (extract.py, G6DEC): writes <capdir>/compute-summary.txt when the capture has a compute record or launch words.
    Loaded by path: extract.sh runs this script with python3 -I (no script directory on sys.path)"""
    import importlib.util
    sp = importlib.util.spec_from_file_location('agxcap_extract', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'extract.py'))
    m = importlib.util.module_from_spec(sp)
    sp.loader.exec_module(m)
    out = os.path.join(d, 'compute-summary.txt')
    recs, nl = m.main(d, out=out, quiet=True)
    if not recs and not nl: os.remove(out)
    return recs, nl


def last_pass_dumps(d):
    """G7DECA: a case with several armed commits (setup passes, then the capture record) has d000 + d00(2K) for the last commit K: the record of the capture is that view, not d000 alone
    (d000 holds the first commit's record: the render-summary of g7_d32s8_dclear_skeep showed the setup pass, ZLS 0)"""
    ks = [int(x[1:]) for x in os.listdir(d) if re.match(r'd\d{3}$', x)]
    k = max(ks) // 2 if ks else 0
    return ('d000', 'd%03d' % (2 * k)) if k else ('d000',)


def main(d, quiet=False):
    cap = Cap(d, last_pass_dumps(d))
    outd = os.path.join(d, 'render-objects')
    os.makedirs(outd, exist_ok=True)
    for f in glob.glob(os.path.join(outd, '*')): os.remove(f)
    S = open(os.path.join(d, 'render-summary.txt'), 'w')
    def P(*a):
        t = ' '.join(str(x) for x in a)
        if not quiet: print(t)
        S.write(t + '\n')
    recs = cap.records()
    P('capture', d, 'regions', len(cap.reg), 'allocations', len(cap.allocs), 'sub-allocations', len(cap.subs))
    P('command records found:', len(recs))
    for n, r in enumerate(recs):
        rec = r['rec']
        P('== record %d kind=%s size S=0x%x usz=0x%x at cpu %x' % (n, r['kind'], r['S'], r['usz'], r['cpu']))
        for nm, fn in (('hdr', 'header'), ('rec', 'rec'), ('tail', 'trailer')):
            open(os.path.join(outd, 'rec%d-%s.bin' % (n, fn)), 'wb').write(r[nm])
        h = r['hdr']
        P('  header words (offsets from the {0x10000,S} word):', ' '.join('+%x=%x' % (o + 8, struct.unpack_from('<I', h, o)[0]) for o in range(0, HDR, 4) if struct.unpack_from('<I', h, o)[0]))
        P('  trailer words:', ' '.join('%x' % struct.unpack_from('<I', r['tail'], o)[0] for o in range(0, len(r['tail']) - 3, 4)))
        for o in range(0, len(rec) - 7, 8):
            v = struct.unpack_from('<Q', rec, o)[0]
            if not v: continue
            nm = NAMES.get(o, (8, ''))[1]
            a = cap.g2a(v) if is_ptr(v) else None
            P('  rec+0x%03x %016x  %s%s' % (o, v, nm, ('   -> call%d alloc gpu %x+%x size %x' % (a[3], a[0], v - a[0], a[2])) if a else ''))
        if r['kind'] != 'render': continue
        pages, edges = closure(cap, rec)
        pool = cap.pool_calls()
        for a in cap.allocs:                       # pass-local pool: every nonzero page of every pool allocation, reached by an edge or not
            if a[3] not in pool: continue
            for pv in range(a[0] & ~(PAGE - 1), a[0] + a[2], PAGE):
                if pv not in pages and nonzero_span(cap.gread(pv, PAGE) or b''): pages[pv] = (a[3], 'pool')
        P('  pass-local pool allocations (calls %s): %d; pages to replay (reachable or pool, nonzero): %d' % (
            '%d..%d' % (min(pool), max(pool)) if pool else '-', len([a for a in cap.allocs if a[3] in pool]), len(pages)))
        with open(os.path.join(outd, 'rec%d-alloc.tsv' % n), 'w') as fa:
            for a in cap.allocs:
                if a[3] in pool or any(pv in pages for pv in range(a[0] & ~(PAGE - 1), a[0] + a[2], PAGE)):
                    b = cap.cread(a[1], a[2]) or b''
                    sp = nonzero_span(b)
                    fa.write('call%d\t%x\t%x\t%s\t%s\n' % (a[3], a[0], a[2], '%x-%x' % sp if sp else 'zero', 'pool' if a[3] in pool else 'reached'))
        for pv in sorted(pages):
            call, kind = pages[pv]
            b = cap.gread(pv, PAGE) or b''
            sp = nonzero_span(b)
            if not sp: continue
            P('    page %x call%d via %s: nonzero %x..%x' % (pv, call, kind, sp[0], sp[1]))
            open(os.path.join(outd, 'rec%d-page-%x.bin' % (n, pv)), 'wb').write(b)
        with open(os.path.join(outd, 'rec%d-edges.tsv' % n), 'w') as fe:
            for e in edges: fe.write('%s\t%s\t%x\tcall%d\n' % e)
        v0 = struct.unpack_from('<Q', rec, 0)[0]
        b = cap.gread(v0, 0x400) or b''
        sp = nonzero_span(b)
        if sp:
            P('  VDM control stream head at %x (nonzero up to +%x):' % (v0, sp[1]))
            for l in fmt_hex(b[:sp[1]], v0): P(l)
    for f in sorted(glob.glob(os.path.join(d, 'rt-*.bin'))): P('render target', os.path.basename(f), os.path.getsize(f), 'bytes')
    if os.path.exists(os.path.join(d, 'pipelines.metallib')): P('pipelines.metallib', os.path.getsize(os.path.join(d, 'pipelines.metallib')), 'bytes')
    try:
        crecs, nl = compute_summary(d)
        P('compute command records (last armed commit view): %d, launches %d%s' % (len(crecs), nl, ' -> compute-summary.txt' if crecs or nl else ''))
    except Exception as e:      # the render summary stands without it
        P('compute decode failed:', repr(e))
    S.close()
    return recs


if __name__ == '__main__':
    main(sys.argv[1])

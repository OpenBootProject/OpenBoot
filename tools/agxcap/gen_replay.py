#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Replay container for one captured render pass (AGXRPL01), written from the macOS 27.3 capture of a scene.

  gen_replay.py <scene-dir> <out.bin> [--heap] [--zcap N] [--list out.txt] [--c-out out.c] [--rec N]

The container holds what the user-mode driver had built for ONE pass, as data for a bare-metal replay on the same machine:
  - the user block (the 0x9d0-byte record the kernel copies, extract_render.py), with its address words as relocation sites
  - one segment per GPU allocation the pass uses: the VDM control stream, state blocks, ESL programs (end-of-tile / background), attachment and
    render-target descriptors, driver tables, scissor / depth-bias arrays, context-switch memory; zero-only allocations are zero fill
  - the render target allocation (flag RT: the replay maps it, the monitor reads it back)
  - optional --heap: the pipeline code heap (needed for a pass that runs a vertex / fragment shader, not for a clear)
  - every relocation site: kind q64 (aligned u64 VA of the data heap 0x100_xxxxxxxx), esl (16 bytes: the two LoadImmediate32 of an ESL
    absolute-VA pair), u32 (a 32-bit low-heap address word in the stream / state pages). Each site says which segment it points into.
Replay at the captured VAs (identity) needs no relocation; replay at other VAs applies the sites. Sites are found by value, so a word that
looks like an address but is data (rare) would be relocated wrongly; --list prints every site with context. Addresses packed in other
ways (VDM / state words that hold a shifted address) are NOT found: the list prints the u32 candidates that look like a low-heap address
in the stream and state pages so they can be checked by hand.

Container layout (little endian):
  0x00 "AGXRPL01"  0x08 u32 version=1  0x0c u32 flags  0x10 u32 nseg  0x14 u32 nrel  0x18 u32 rec_off  0x1c u32 rec_len  0x20 u32 seg_off
  0x24 u32 rel_off  0x28 u32 total_len  0x2c.. reserved to 0x40
  seg (32 bytes): u64 gpu; u32 size (mapped bytes); u32 data_off (file offset, 0 = zero fill); u32 data_len; u32 data_start (offset of the data in the
                  segment); u32 kind (0 data, 1 zero fill, 2 render target, 3 code heap, 4 gap = zero page of an ESL target the capture has no mapping for); u32 call (capture sel9 call number)
  rel (24 bytes): u32 seg (0xffffffff = the user block); u32 off; u32 kind (0 q64, 1 esl, 2 u32, 3 sh4, 4 vdm6, 5 shdr, 6 jmp); u32 pad; u64 target (captured VA)
Shifted address forms (clear-nothing-report.md, 2026-11-20, r_clear): sh4 = an 8-aligned u64 whose bits 39:0 hold VA >> 4 (attachment descriptor +0x28 / +0x30:
render target storage and tag plane; searched only in data pages without ESL pairs, target 256-byte aligned); vdm6 = the program address of a 0x4000002e
control-stream command: +0xc bits 27:0 = (VA - 2^40) >> 6, i.e. an offset from the data-heap (USC) base 2^40; byte 0 of +8 is NOT address bits (0x40 in the
clear's two fast-clear launches, 0x00 in r2_t0's vertex launch that points at the same 0x10000128000: render-recipe-report.md, 2026-11-20), it is kept.
shdr (render-recipe-report.md): the 10-byte shader-load instruction (MC opcode 12942) of an ESL program, byte 0 = 0x07 | VA bits 7:6, byte 1 = VA bits 15:8,
bytes 2..3 = {0x40 fragment, 0x48 vertex, 0x58 compute/driver, ...} 0x0e, bytes 4..5 = 0, bytes 6..9 = VA bits 47:16 (checked against Apple's encoder under
emulation); its target is a USC-heap allocation (0x10000000000: driver and pipeline shaders) that the closure does not reach, so the allocation is added as a
code-heap segment. Without it the fast-clear launches of a clear fetch their shaders from an unmapped VA.
jmp: the 10-byte MC opcode 476 that ends the fast-clear launch programs with an absolute, 2-aligned heap address (0x1000000cb00 / 0x1000000d400 in r2):
address bit b (1..47) sits at instruction bit JMP_POS[b-1] (found by flipping each address bit through Apple's encoder under emulation).
"""
import os, sys, struct, argparse
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import extract_render as X

K_DATA, K_ZERO, K_RT, K_HEAP, K_GAP = 0, 1, 2, 3, 4
R_Q64, R_ESL, R_U32, R_SH4, R_VDM6, R_SHDR, R_JMP = 0, 1, 2, 3, 4, 5, 6
SH4_MASK = (1 << 40) - 1
PIN_LOW = 0x10000      # segments below this VA (the VDM state table at VA 0) keep their VA when rebased, as agx_rpl_plan
KNAMES = ('q64', 'esl', 'u32', 'sh4', 'vdm6', 'shdr', 'jmp')
PAGE = 0x1000
# user-block words that are never addresses but can look like one (render-recipe-report.md): +0x240 flag bytes (0x00000100_00000000 = 2^40 in every clear
# from 255x255 up), +0x498 / +0x840 the target size as two u32 (256x256 = 0x100_00000100)
REC_NONPTR = {0x240, 0x248, 0x250, 0x498, 0x840, 0x848, 0x890}


def scan_sites(rec, segs):
    """(rels, unresolved ESL pairs): q64 / esl / u32 sites that point into a segment. u32 sites only where a low-heap segment starts with a
    {length << 6, address} pair table (the VDM control stream and its state records: a nonzero word with its low 6 bits clear, then a 4-aligned
    low-heap address); any other 32-bit word is data."""
    def seg_of(va):
        for i, s in enumerate(segs):
            if s['gpu'] <= va < s['gpu'] + s['size']: return i
    rels, unres = [], []
    for o in range(0, len(rec) - 7, 8):
        v = struct.unpack_from('<Q', rec, o)[0]
        if o in REC_NONPTR: continue
        if X.is_ptr(v) and seg_of(v) is not None: rels.append((-1, o, R_Q64, v))
    for si, s in enumerate(segs):
        b = s['body']
        if not b: continue
        base = s['start']
        for o in (range(0, len(b) - 7, 8) if s['kind'] != K_HEAP else ()):      # code: no data words
            v = struct.unpack_from('<Q', b, o)[0]
            if (1 << 40) <= v < (1 << 41) and seg_of(v) is not None: rels.append((si, base + o, R_Q64, v))
        for o, va in (X.esl_pairs(b) if s['kind'] != K_HEAP else []):      # the code heap holds ISA bytes that alias the pair pattern
            if seg_of(va) is not None: rels.append((si, base + o, R_ESL, va))
            elif (1 << 40) <= va < (1 << 40) + 0x10000000: unres.append((si, base + o, va))
        if s['kind'] == K_DATA:
            for o, va in shdr_sites(b):
                if seg_of(va) is not None: rels.append((si, base + o, R_SHDR, va))
            for o, va in jmp_sites(b):
                if seg_of(va) is not None and segs[seg_of(va)]['kind'] == K_HEAP: rels.append((si, base + o, R_JMP, va))
        q64s = {r[1] for r in rels if r[0] == si}
        if s['kind'] in (K_DATA,) and not X.esl_pairs(b):
            for o in range(0, len(b) - 7, 8):
                v = (struct.unpack_from('<Q', b, o)[0] & SH4_MASK) << 4
                if base + o not in q64s and (1 << 40) <= v < (1 << 41) and not v & 0xff and seg_of(v) is not None: rels.append((si, base + o, R_SH4, v))
        if s['gpu'] < (1 << 32):
            for o, v in vdm6_sites(b):
                if seg_of(v) is not None: rels.append((si, base + o, R_VDM6, v))
            for o, v, co, cv in ppf_sites(b):
                if seg_of(v) is not None: rels.append((si, base + o, R_VDM6, v))
                if seg_of(cv) is not None: rels.append((si, base + co, R_U32, cv))
        if s['gpu'] < (1 << 32):
            for o in range(0, len(b) - 7, 4):
                w, v = struct.unpack_from('<II', b, o)
                if w and not w & 0x3f and 0x10000 <= v < 0x1000000 and not v & 3 and seg_of(v) is not None and segs[seg_of(v)]['gpu'] < (1 << 32):
                    rels.append((si, base + o + 4, R_U32, v))
    rels.sort(key=lambda r: (r[0], r[1]))
    return rels, unres


JMP_POS = (7, 12, 13, 14, 17, 19, 21, 22, 23, 8, 9, 10, 11, 28, 32, 33, 34, 35, 36, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58,
           62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78)


def jmp_get(b, o):
    w = int.from_bytes(b[o:o + 10], 'little')
    return sum(((w >> p) & 1) << (i + 1) for i, p in enumerate(JMP_POS))


def jmp_set(b, o, va):
    w = int.from_bytes(b[o:o + 10], 'little')
    for i, p in enumerate(JMP_POS): w = (w & ~(1 << p)) | (((va >> (i + 1)) & 1) << p)
    b[o:o + 10] = w.to_bytes(10, 'little')


def jmp_sites(b):
    out = []
    for o in range(0, len(b) - 9, 2):
        if b[o] == 0x5e and (b[o + 2] & 0x15) == 0x11 and (b[o + 3] & 0x0f) == 0x0e and not b[o + 4] & 0xe0 and b[o + 5] == 0 and (b[o + 7] & 0x38) == 0x20 and not b[o + 9] & 0x80:
            va = jmp_get(b, o)
            if (1 << 40) <= va < (1 << 41): out.append((o, va))
    return out


def shdr_get(b, o):
    return (b[o] & 0xc0) | b[o + 1] << 8 | struct.unpack_from('<I', b, o + 6)[0] << 16


def shdr_sites(b):
    """(offset, VA) of every shader-load instruction (see the module text) at 2-aligned offsets, VA in the data heap"""
    out = []
    for o in range(0, len(b) - 9, 2):
        if b[o] & 0x3f == 7 and b[o + 3] == 0x0e and b[o + 2] in (0x40, 0x48, 0x50, 0x58) and b[o + 4] == 0 and b[o + 5] == 0:
            va = shdr_get(b, o)
            if (1 << 40) <= va < (1 << 41): out.append((o, va))
    return out


def sub_target_len(cap, va):
    """bytes of a render target that is a sel9 sub-allocation at va (cpu 0): level-0 data + tag plane (agxfb.Layout, Mesa ail rules) from in-word 1 (w, h)
    and byte 3 of in-word 2 (bytes per pixel); 0 when no sub-allocation starts at va"""
    import agxfb
    for x in cap.subs:
        iw = x[4]
        if x[0] != va or len(iw) < 12: continue
        w, h, bpp = iw[1] & 0xffff, (iw[1] >> 16) & 0xffff, (iw[2] >> 24) & 0xff
        if bpp not in agxfb.TILE or not w or not h: return 0
        L = agxfb.Layout(w, h, bpp, 1 << ((iw[2] >> 44) & 0xf), max(1, (iw[2] >> 8) & 0xf))
        return L.data + (L.meta if (iw[11] >> 34) & 1 else 0)
    return 0


def build(scene, heap=False, zcap=0x10000, whole=False, rec_index=0):
    """whole: a render target inside an allocation that is no sel9 sub-allocation (a view of one mip level / array slice / cube face / 3-D plane: r3_rt_mip1,
    r3_rt_slice1, r3_rt_cube3, r3_rt_3d2) makes the whole allocation the render target segment (batch 3, mkset14.py); default: refused as before"""
    cap = X.Cap(scene)
    recs = [r for r in cap.records() if r['kind'] == 'render']
    if not recs: raise SystemExit('no render record in %s' % scene)
    if rec_index >= len(recs): raise SystemExit('%s has %d render record(s), no record %d' % (scene, len(recs), rec_index))
    r = recs[rec_index]
    rec = bytearray(r['rec'])
    rec_c = bytearray(rec)
    for o in REC_NONPTR: rec_c[o:o + 8] = bytes(8)
    pages, edges = X.closure(cap, bytes(rec_c))
    pool = cap.pool_calls()
    allocs = {}      # call -> (gpu, cpu, size)
    reasons = {}
    for a in cap.allocs:
        if a[3] in pool and not cap.is_heap(a): allocs[a[3]] = a; reasons[a[3]] = 'pool'
    for pv, (call, kind) in pages.items():
        a = cap.g2a(pv)
        if a and (heap or not cap.is_heap(a)) and a[3] not in allocs: allocs[a[3]] = a; reasons[a[3]] = kind
    if heap:
        for a in cap.allocs:
            if cap.is_heap(a): allocs[a[3]] = a; reasons[a[3]] = 'heap'
    # render targets (trailer entries: u32[4] header {0, n, 1, 0}, then n x 6 words {va_lo, va_hi, id, bpp?, 0xc, fmt})
    t = r['tail']; n = struct.unpack_from('<I', t, 4)[0]
    rts, priv, subrt = [], [], {}
    for i in range(n):
        lo, hi = struct.unpack_from('<II', t, 16 + 24 * i)
        a = cap.g2a(hi << 32 | lo)
        # a target inside a bigger allocation (r_dep_d16, r_dep_s8, r_fmt_r8/rg8/r16f: at 0x1000001d000 = +0x5000 in the 0x20000 pool 0x10000018000, which also
        # holds the vertex data; not 16 KiB aligned, so it cannot be a segment of its own): the allocation stays a data segment (its vertex bytes are replayed)
        # and the target is a sub-range of it (subrt: captured VA, length = the texture's data + tag plane from its sel9 in-words). The monitor finds a target
        # by captured VA + offset inside any segment (agx_fwboot.c rnd_stage_off), so the pre-pass image and the verdict need no target segment.
        if a and a[0] != (hi << 32 | lo):
            va = hi << 32 | lo
            ln = sub_target_len(cap, va)
            if whole and not ln and not [x for x in cap.subs if x[0] == va]:
                rts.append(a); allocs[a[3]] = a; reasons[a[3]] = 'rt'
                continue
            if not ln or va + ln > a[0] + a[2]: raise SystemExit('%s: render target 0x%x lies inside allocation 0x%x (+0x%x), no texture size: not supported' % (scene, va, a[0], va - a[0]))
            subrt.setdefault(a[3], []).append((va, ln))
            if a[3] not in allocs or reasons[a[3]] == 'rt': allocs[a[3]] = a; reasons[a[3]] = 'pool'
            continue
        if a: rts.append(a); allocs[a[3]] = a; reasons[a[3]] = 'rt'
        else: priv.append(hi << 32 | lo)
    segs = []
    for call in sorted(allocs, key=lambda c: allocs[c][0]):
        gpu, cpu, size, _, _ = allocs[call]
        data = cap.cread(cpu, size) or b''
        pgs = [data[o:o + PAGE] for o in range(0, len(data), PAGE)]
        nzi = [i for i, p in enumerate(pgs) if any(p)]
        is_rt = reasons[call] == 'rt'
        kind = K_RT if is_rt else (K_HEAP if reasons[call] == 'heap' else (K_DATA if nzi else K_ZERO))
        if is_rt: nzi = []           # the target's contents are not replayed (the pass writes them)
        if nzi:
            start, end = nzi[0] * PAGE, (nzi[-1] + 1) * PAGE
            for va, ln in subrt.get(call, ()):         # the sub-range target lies inside the mapped part (its pre-pass bytes are in the body)
                start, end = min(start, va - gpu & ~(PAGE - 1)), max(end, va - gpu + ln + PAGE - 1 & ~(PAGE - 1))
            body = data[start:end]
            mapped = size if (kind == K_HEAP or size <= zcap) else max(zcap, end + 0x3fff & ~0x3fff)
        else:
            start, body = 0, b''
            mapped = size if size <= zcap or is_rt else zcap
            for va, ln in subrt.get(call, ()):         # a sub-range target in an all-zero allocation (r3_fbc_lossy): map up to its end
                mapped = max(mapped, min(size, va - gpu + ln + 0x3fff & ~0x3fff))
        segs.append(dict(gpu=gpu, size=mapped, full=size, start=start, body=body, kind=kind, call=call, why=reasons[call], subrt=subrt.get(call, [])))
        if subrt.get(call): segs[-1]['why'] += ' + render target sub-range ' + ','.join('%x+%x' % (va - gpu, ln) for va, ln in subrt[call])
    # trailer targets without a CPU mapping (the private MSAA surface of r_ms2/ms4/ms8, r2_f_interp_sample: a sel9 sub-allocation with cpu 0): the pass may write
    # them, so they are mapped as zero fill of the sub-allocation's size (gate12-prep-report.md). Their macOS contents are in no dump; zero is a hypothesis.
    for va in priv:
        sub = [x for x in cap.subs if x[0] == va]
        if not sub or any(x['gpu'] < va + sub[0][2] and va < x['gpu'] + x['size'] for x in segs): continue
        segs.append(dict(gpu=va, size=sub[0][2], full=sub[0][2], start=0, body=b'', kind=K_ZERO, call=sub[0][3], why='rt private (no CPU mapping): zero fill'))
    rels, unres = scan_sites(rec, segs)
    # ESL pairs whose target lies in no allocation of the capture (the 0x110000 page: GPU-only memory without a CPU mapping): map a zero page there
    for va in sorted(set(u[2] for u in unres)):
        base = va & ~0x7fff
        if not any(x['gpu'] <= va < x['gpu'] + x['size'] for x in segs):
            segs.append(dict(gpu=base, size=0x8000, full=0x8000, start=0, body=b'', kind=K_GAP, call=0, why='gap: ESL target without a mapping in the capture'))
    # shader-load targets: the USC heap allocation(s), mapped in full, as code-heap segments
    for s in list(segs):
        if s['kind'] != K_DATA: continue
        for o, va in shdr_sites(s['body']):
            a = cap.g2a(va)
            if a and (heap or not cap.is_heap(a)) and not any(x['gpu'] <= va < x['gpu'] + x['size'] for x in segs):
                data = cap.cread(a[1], a[2]) or b''
                segs.append(dict(gpu=a[0], size=a[2], full=a[2], start=0, body=data, kind=K_HEAP, call=a[3], why='shader heap (shdr target)'))
    for s in segs:      # a shader target inside a segment that a data word reached first (256x256: the scissor entry {0x100, 0x100}) is code all the same
        if s['kind'] == K_DATA and any(x['gpu'] <= va < x['gpu'] + x['full'] for x in [s] for t in segs if t['kind'] == K_DATA for o, va in shdr_sites(t['body'])):
            a = cap.g2a(s['gpu'])
            s.update(kind=K_HEAP, start=0, body=cap.cread(a[1], a[2]) or b'', size=a[2], why='shader heap (shdr target)')
    # the device-level VDM state table at GPU VA 0 (call 26 in r2: 0x40-byte records 0x80000000 / 0x1010, one pair per pipeline): the stream names it by a
    # bare 32-bit VA below 0x10000 ({0x500, 0x1c0} after the vertex launch; gp-t2 faulted reading 0x1c0, requestor dVDM_SSD). Only the control stream is
    # searched (state pages hold small words that look like pairs). The segment keeps VA 0 when rebased (plan, agx_rpl_plan) and has no relocation site.
    u0 = struct.unpack_from('<Q', rec, 0)[0]
    for s in list(segs):
        if not (s['body'] and s['gpu'] <= u0 < s['gpu'] + s['full']): continue
        b = s['body']
        for o in range(0, len(b) - 7, 4):
            w, v = struct.unpack_from('<II', b, o)
            if not (w and not w & 0x3f and w < 0x10000 and v and v < PIN_LOW and not v & 0x3f): continue
            a = cap.g2a(v)
            if not a or a[0] >= PIN_LOW or any(x['gpu'] <= v < x['gpu'] + x['size'] for x in segs): continue
            data = cap.cread(a[1], a[2]) or b''
            nzi = [i for i in range(0, len(data), PAGE) if any(data[i:i + PAGE])]
            body = data[:nzi[-1] + PAGE] if nzi else b''
            segs.append(dict(gpu=a[0], size=a[2], full=a[2], start=0, body=body, kind=K_DATA if body else K_ZERO, call=a[3],
                             why='VDM state table (stream pair at +%x)' % (s['start'] + o)))
    segs.sort(key=lambda x: x['gpu'])
    rels, unres = scan_sites(rec, segs)
    return cap, r, bytes(rec), segs, rels, edges


def pack(rec, segs, rels):
    nseg, nrel = len(segs), len(rels)
    seg_off = 0x40
    rel_off = seg_off + 32 * nseg
    rec_off = rel_off + 24 * nrel
    pos = (rec_off + len(rec) + 0xfff) & ~0xfff
    entries = []
    blob = b''
    for s in segs:
        if s['body']:
            entries.append((pos + len(blob), len(s['body']))); blob += s['body']
            blob += b'\0' * (-len(blob) % 16)
        else: entries.append((0, 0))
    out = bytearray(0x40)
    out[0:8] = b'AGXRPL01'
    total = pos + len(blob)
    struct.pack_into('<10I', out, 8, 1, 0, nseg, nrel, rec_off, len(rec), seg_off, rel_off, total, 0)
    for s, (do, dl) in zip(segs, entries):
        out += struct.pack('<QIIIIII', s['gpu'], s['size'], do, dl, s['start'], s['kind'], s['call'])
    for (si, off, kind, target) in rels:
        out += struct.pack('<IIIIQ', 0xffffffff if si < 0 else si, off, kind, 0, target)
    out += rec
    out += b'\0' * (pos - len(out))
    out += blob
    assert len(out) == total
    return bytes(out)


# ---- the same relocation the C code does (agx_rpl_apply), used here to verify a rebase ----
def esl_set(buf, o, va):
    lo = X.esl_encode_half(va & 0xffffffff, buf[o:o + 8])
    hi = X.esl_encode_half(va >> 32, buf[o + 8:o + 16])
    buf[o:o + 8] = lo; buf[o + 8:o + 16] = hi


def vdm6_get(buf, o):
    # offset from the data-heap base 2^40: (VA - 2^40) >> 6 in bits 27:0 of the word at o + 4; byte 0 of the word at o is a flag byte (kept)
    return (1 << 40) + ((struct.unpack_from('<I', buf, o + 4)[0] & 0x0fffffff) << 6)


def vdm6_sites(b):
    """(site, VA) of every 0x4000002e VDM launch at a 4-aligned offset (P9HANG round 14 D1: record 1's vertex launch of g_p9_dwm9lit sits at +0xbc); site = header + 8"""
    out = []
    for o in range(0, len(b) - 0xf, 4):
        if struct.unpack_from('<I', b, o)[0] == 0x4000002e:
            v = vdm6_get(b, o + 8)
            if (1 << 40) <= v < (1 << 41): out.append((o + 8, v))
    return out


def ppf_sites(b):
    """PPP FS state blocks (agx3_ppp_fs_pack, 7 words; P9HANG round 14 D1): w0 = w4 = 0x01000000, w5 bits 27:0 = (fragment ESL program - 2^40) >> 6 (the vdm6 field
    form: site = w4, the field is read at site + 4), w2 = cf_bindings - 2^40 (32-bit offset, relocated as u32: old - target + new). (site, VA, cf site, cf VA)."""
    out = []
    for o in range(0, len(b) - 0x1b, 4):
        w = struct.unpack_from('<7I', b, o)
        if w[0] == 0x01000000 and w[4] == 0x01000000 and w[5] and not w[5] >> 28:
            out.append((o + 0x10, vdm6_get(b, o + 0x10), o + 8, (1 << 40) + w[2]))
    return out


def plan(segs, base_lo, base_hi):
    """destination VA of every segment: low-heap segments (captured VA < 4 GiB) packed from base_lo, the others from base_hi (64 KiB steps).
    base 0 keeps the captured VA of that class (identity)."""
    dst = []; cur = {0: base_lo, 1: base_hi}
    for s in segs:
        c = 1 if s['gpu'] >= (1 << 32) else 0
        if cur[c] == 0 or s['gpu'] < PIN_LOW: dst.append(s['gpu'])
        else:
            dst.append(cur[c]); cur[c] += (s['size'] + 0xffff) & ~0xffff
    return dst


def rebase(segs, rec, rels, base_lo, base_hi):
    """returns (new bases per segment, relocated segment bodies, relocated rec, refused sites)"""
    dst = plan(segs, base_lo, base_hi)
    bodies = [bytearray(s['body']) for s in segs]
    rec = bytearray(rec)
    def seg_of(va):
        for i, s in enumerate(segs):
            if s['gpu'] <= va < s['gpu'] + s['size']: return i
    bad = 0
    for (si, off, kind, target) in rels:
        ti = seg_of(target)
        new = dst[ti] + (target - segs[ti]['gpu'])
        if si < 0: buf, o = rec, off
        else: buf, o = bodies[si], off - segs[si]['start']
        if kind == R_Q64:
            old = struct.unpack_from('<Q', buf, o)[0]
            struct.pack_into('<Q', buf, o, (old - target + new) & (2 ** 64 - 1))
        elif kind == R_ESL:
            if (X.esl_half(buf[o:o + 8]) | X.esl_half(buf[o + 8:o + 16]) << 32) != target: bad += 1; continue
            esl_set(buf, o, new)
        elif kind == R_SH4:
            old = struct.unpack_from('<Q', buf, o)[0]
            if (old & SH4_MASK) << 4 != target or new & 0xf: bad += 1; continue
            struct.pack_into('<Q', buf, o, (old & ~SH4_MASK) | new >> 4)
        elif kind == R_VDM6:
            if vdm6_get(buf, o) != target or new & 0x3f or not (1 << 40) <= new < (1 << 40) + (1 << 34): bad += 1; continue
            struct.pack_into('<I', buf, o + 4, (struct.unpack_from('<I', buf, o + 4)[0] & 0xf0000000) | (((new - (1 << 40)) >> 6) & 0x0fffffff))
        elif kind == R_JMP:
            if jmp_get(buf, o) != target or new & 1: bad += 1; continue
            jmp_set(buf, o, new)
        elif kind == R_SHDR:
            if shdr_get(buf, o) != target or new & 0x3f: bad += 1; continue
            buf[o] = (buf[o] & 0x3f) | (new & 0xc0); buf[o + 1] = (new >> 8) & 0xff
            struct.pack_into('<I', buf, o + 6, (new >> 16) & 0xffffffff)
        else:
            old = struct.unpack_from('<I', buf, o)[0]
            nv = old - target + new
            if not 0 <= nv < 1 << 32: bad += 1; continue
            struct.pack_into('<I', buf, o, nv)
    return dst, bodies, bytes(rec), bad


def verify(segs, rec, rels):
    """rebase (low heap to 16 MiB, the rest to 0x10020000000: the sh4 field holds 44 bits, vdm6 keeps VA bits 37:34 zero) and check every site decodes to
    its new target; identity must be a no-op"""
    dst, bodies, rrec, bad = rebase(segs, rec, rels, 0x1000000, 0x10020000000)
    def seg_of(va):
        for i, s in enumerate(segs):
            if s['gpu'] <= va < s['gpu'] + s['size']: return i
    nok = 0
    for (si, off, kind, target) in rels:
        ti = seg_of(target); want = dst[ti] + (target - segs[ti]['gpu'])
        buf, o = (rrec, off) if si < 0 else (bodies[si], off - segs[si]['start'])
        if kind == R_Q64: got = struct.unpack_from('<Q', buf, o)[0]
        elif kind == R_ESL: got = X.esl_half(buf[o:o + 8]) | X.esl_half(buf[o + 8:o + 16]) << 32
        elif kind == R_SH4: got = (struct.unpack_from('<Q', buf, o)[0] & SH4_MASK) << 4
        elif kind == R_VDM6: got = vdm6_get(buf, o)
        elif kind == R_SHDR: got = shdr_get(buf, o)
        elif kind == R_JMP: got = jmp_get(buf, o)
        else: got = struct.unpack_from('<I', buf, o)[0]
        if kind == R_Q64 and (got - want) == (struct.unpack_from('<Q', (rec if si < 0 else segs[si]['body']), (off if si < 0 else off - segs[si]['start']))[0] - target): nok += 1
        elif got == want: nok += 1
    d2, b2, r2, bad2 = rebase(segs, rec, rels, 0, 0)
    ident = r2 == rec and all(bytes(b) == s['body'] for b, s in zip(b2, segs)) and not bad2
    return nok, len(rels), bad + (0 if ident else 1)


def listing(scene, cap, r, rec, segs, rels):
    L = ['replay container of %s (macOS 27.3 capture)' % scene, '%d segments, %d relocation sites, user block %d bytes' % (len(segs), len(rels), len(rec)), '',
         'segments (kind: 0 data, 1 zero fill, 2 render target, 3 code heap, 4 gap):', '  gpu va          mapped   full     data_start data_len kind call why']
    for s in segs: L.append('  %-15x %-8x %-8x %-10x %-8x %-4d %-4d %s' % (s['gpu'], s['size'], s['full'], s['start'], len(s['body']), s['kind'], s['call'], s['why']))
    L += ['', 'relocation sites (seg -1 = user block): seg offset kind target(segment+off)']
    def seg_of(va):
        for i, s in enumerate(segs):
            if s['gpu'] <= va < s['gpu'] + s['size']: return i
    for si, off, kind, target in rels:
        ti = seg_of(target)
        L.append('  %-3d %05x %-4s %x -> seg%d+%x' % (si, off, KNAMES[kind], target, ti, target - segs[ti]['gpu']))
    unres = []
    for si, s in enumerate(segs):
        b = s['body']
        for o, va in X.esl_pairs(b) if b and s['kind'] != K_HEAP else []:
            if seg_of(va) is None: unres.append((si, s['start'] + o, va))
    L += ['', 'ESL address pairs that point at no captured segment (left as is; they name GPU-only memory or allocations without a CPU mapping):']
    for si, o, va in unres: L.append('  seg%d+%x -> %x' % (si, o, va))
    return '\n'.join(L) + '\n'


def c_array(name, blob):
    out = ['/* generated by tools/agxcap/gen_replay.py from a macOS 27.3 capture; replay data for the same machine, not part of win/, not committed */',
           '#include <stdint.h>', '#include <stddef.h>', 'static const uint8_t blob[] = {']
    for i in range(0, len(blob), 16): out.append('    ' + ','.join('0x%02x' % b for b in blob[i:i + 16]) + ',')
    out += ['};', 'const void *agx_replay_data(size_t *len) { *len = sizeof blob; return blob; }', '']
    return '\n'.join(out)


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('scene'); ap.add_argument('out')
    ap.add_argument('--heap', action='store_true'); ap.add_argument('--zcap', type=lambda x: int(x, 0), default=0x10000)
    ap.add_argument('--list'); ap.add_argument('--c-out')
    ap.add_argument('--rec', type=int, default=0, help='which render record of the capture (0 = the first, as before)')
    a = ap.parse_args()
    cap, r, rec, segs, rels, edges = build(a.scene, a.heap, a.zcap, rec_index=a.rec)
    blob = pack(rec, segs, rels)
    open(a.out, 'wb').write(blob)
    nok, n, bad = verify(segs, rec, rels)
    print('%s: %d segments, %d sites, %d bytes; rebase check %d/%d sites ok, %d refused' % (os.path.basename(a.scene.rstrip('/')), len(segs), len(rels), len(blob), nok, n, bad))
    if a.list: open(a.list, 'w').write(listing(a.scene, cap, r, rec, segs, rels))
    if a.c_out: open(a.c_out, 'w').write(c_array('agx_replay_blob', blob))
    if nok != n or bad: sys.exit(1)

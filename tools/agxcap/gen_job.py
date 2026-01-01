#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Replay job of a two-record macOS capture (the source pass + the blur of g_p9_dwm9lit / g_p9_pk, P9HANG round 13) for the KMD's file render job
(RenderJob 1, RenderBase, `agxlog -r`: core/agx_rndjob.c).

  gen_job.py <scene-dir> <outdir> <name> [--map FILE] [--rpl2bridge PATH]

1. gen_replay.build() of record 0 and record 1 (--heap: Apple's USC and pipeline heaps). Both come from the same before-trap4 dump, so the allocations they share
   are byte-identical (checked); the union = record 1's segments + record 0's own (its render target).
2. Zero-fill pools that no relocation site and no user-block word names and that lie outside the core's arena windows are dropped (listed), so the set is staged in
   the arena (a later replay of the same boot restages in place).
3. Both render targets are private on macOS (no CPU mapping): zero fill, no kind-2 segment; rpl2bridge is told their VAs (--rt, --pre).
4. --map FILE (form b): lines "<apple segment VA> <new VA>"; listed segments move, every site is relocated (gen_replay's code), and so are the ESL address pairs in
   the code heaps that point into a moved segment (gen_replay does not scan code; they are listed). Without --map (form a) every VA is Apple's.
   Round 14 part 2: vacheck.check(--orig) then proves that every address word of the original layout (every form, incl. the PPP FS / 4-aligned VDM shader fields that
   gen_replay now finds) that names a moved segment names it at its new VA; a miss refuses the build (rpb_dwm9lit of 165 is refused).
   --one: record 1 (the blur) alone, one render record (no --pre). --extents RPL: extents of RPL this set lacks are added as zero segments (one extent set with the
   rpc_* jobs, design b). --fill RPL VA: the segment at new VA takes RPL's bytes of the same extent (the one-record forms take rpc_b00's source texture and target).
5. The set is written relocated with no sites (nrel 0), the record-0 user block as <name>.pre.bin, the picture <name>.rgba (AGXRGB01 of rt-color0.bin), the
   expectation <name>.exp (AGXEXP02, pixels only: the blur's target), then rpl2bridge makes <name>.rpl / .crc (two render records, ABI v2) in outdir.
Apple bytes: the outputs are capture data for replay on the same machine; they stay in artifact directories, never in the tree.
"""
import argparse, os, struct, subprocess, sys, zlib
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_replay as G          # noqa: E402
import extract_render as X      # noqa: E402
import vacheck as V             # noqa: E402

ARENA = ((0, 0x80000), (0x340000, 0x40000), (1 << 40, 0x580000))   # core/agx_render.h AGX_RPL_ARENA_WINS


def in_arena(va, size):
    return any(a <= va and va + size <= a + n for a, n in ARENA)


def targets(r):
    t = r['tail']; n = struct.unpack_from('<I', t, 4)[0]
    return [struct.unpack_from('<II', t, 16 + 24 * i) for i in range(n)]


def union(b0, b1):
    """segments of record 1, plus record 0's own; sites of both (record 0's user-block sites returned apart)"""
    _, r0, rec0, s0, rel0, _ = b0
    _, r1, rec1, s1, rel1, _ = b1
    by1 = {s['gpu']: s for s in s1}
    for s in s0:
        o = by1.get(s['gpu'])
        if o and (o['body'] != s['body'] or o['size'] != s['size'] or o['start'] != s['start']):
            raise SystemExit('segment 0x%x differs between the two records' % s['gpu'])
    segs = sorted(s1 + [s for s in s0 if s['gpu'] not in by1], key=lambda s: s['gpu'])
    idx = {s['gpu']: i for i, s in enumerate(segs)}
    seen, rels = set(), []
    for src, rl in ((s1, rel1), (s0, rel0)):
        for si, off, kind, tgt in rl:
            if si < 0: continue
            k = (src[si]['gpu'], off)
            if k not in seen: seen.add(k); rels.append((idx[src[si]['gpu']], off, kind, tgt))
    rel_u1 = [x for x in rel1 if x[0] < 0]
    rel_u0 = [x for x in rel0 if x[0] < 0]
    return segs, rels, rec1, rec0, rel_u1, rel_u0, r0, r1


def seg_of(segs, va):
    for i, s in enumerate(segs):
        if s['gpu'] <= va < s['gpu'] + s['size']: return i


def drop_unnamed(segs, rels, recs, keep):
    named = {seg_of(segs, t) for _, _, _, t in rels}
    for rec in recs:
        for o in range(0, len(rec) - 7, 8):
            v = struct.unpack_from('<Q', rec, o)[0]
            i = seg_of(segs, v) if v else None
            if i is not None: named.add(i)
    for va in keep: named.add(seg_of(segs, va))
    out, dropped = [], []
    for i, s in enumerate(segs):
        if s['kind'] == G.K_ZERO and not s['body'] and i not in named and not in_arena(s['gpu'], s['size']): dropped.append(s)
        else: out.append(s)
    remap = {s['gpu']: i for i, s in enumerate(out)}
    rels = [(remap[segs[si]['gpu']], off, k, t) for si, off, k, t in rels]
    return out, rels, dropped


def heap_pairs(segs, moved):
    """ESL address pairs inside code-heap segments that point into a moved segment (form b only)"""
    out = []
    for si, s in enumerate(segs):
        if s['kind'] != G.K_HEAP or not s['body']: continue
        for o, va in X.esl_pairs(s['body']):
            ti = seg_of(segs, va)
            if ti is not None and segs[ti]['gpu'] in moved: out.append((si, s['start'] + o, G.R_ESL, va))
    return out


def relocate(segs, rels, rec, rel_u, dst):
    """gen_replay.rebase with an explicit destination per segment; returns bodies, rec, refused sites"""
    plan0 = G.plan
    try:
        G.plan = lambda s, lo, hi: dst
        _, bodies, rrec, bad = G.rebase(segs, rec, rels + rel_u, 0, 0)
    finally:
        G.plan = plan0
    return bodies, rrec, bad


def exp_file(va, length, w, h, fmt=70):
    """AGXEXP02, one target 'color0', pixels only (header flag bit 0): the post image is not compared (zero), runs none"""
    d = bytearray(0x80)
    pos = 0x40 + 0x80
    struct.pack_into('<QIIIIIIII', d, 0, va, length, pos, w, h, fmt, 1, 0, 0)
    d[0x58:0x58 + 16] = b'color0'.ljust(16, b'\0')
    body = bytes(d) + bytes(length)
    h0 = bytearray(0x40)
    h0[0:8] = b'AGXEXP02'
    struct.pack_into('<IIIII', h0, 8, 2, 1, 0x40 + len(body), zlib.crc32(body) & 0xffffffff, 1)
    return bytes(h0) + body


def rgba_file(w, h, px):
    return b'AGXRGB01' + struct.pack('<6I', 1, w, h, 0, 0x20, zlib.crc32(px) & 0xffffffff) + px


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('scene'); ap.add_argument('outdir'); ap.add_argument('name')
    ap.add_argument('--map'); ap.add_argument('--rpl2bridge', default=os.path.join(HERE, '..', '..', 'tests', 'agxumd_host', 'build', 'rpl2bridge'))
    ap.add_argument('--one', action='store_true', help='record 1 (the blur) alone: one render record, no --pre')
    ap.add_argument('--extents', action='append', default=[], help='container whose extents this job lacks are added as zero segments (one set for design b)')
    ap.add_argument('--fill', nargs=2, action='append', default=[], metavar=('RPL', 'VA'), help='the segment at new VA VA takes its bytes from RPL (same extent)')
    ap.add_argument('--except', dest='exc', help='vacheck exception file')
    a = ap.parse_args()
    b0 = G.build(a.scene, True, 0x10000, rec_index=0)
    b1 = G.build(a.scene, True, 0x10000, rec_index=1)
    segs, rels, rec1, rec0, rel_u1, rel_u0, r0, r1 = union(b0, b1)
    t0, t1 = targets(r0), targets(r1)
    if len(t0) != 1 or len(t1) != 1: raise SystemExit('one colour target per record expected (%d, %d)' % (len(t0), len(t1)))
    rt0, rt1 = t0[0][1] << 32 | t0[0][0], t1[0][1] << 32 | t1[0][0]
    segs, rels, dropped = drop_unnamed(segs, rels, (rec0, rec1), (rt0, rt1))
    dst = [s['gpu'] for s in segs]
    moved, extra = {}, []
    if a.map:
        for ln in open(a.map):
            f = ln.split('#')[0].split()
            if f: moved[int(f[0], 0)] = int(f[1], 0)
        for va in moved:
            if seg_of(segs, va) is None or segs[seg_of(segs, va)]['gpu'] != va: raise SystemExit('--map: 0x%x is no segment start' % va)
        dst = [moved.get(s['gpu'], s['gpu']) for s in segs]
        extra = heap_pairs(segs, moved)
    bodies, nrec1, bad1 = relocate(segs, rels + extra, rec1, rel_u1, dst)
    _, nrec0, bad0 = relocate(segs, rels + extra, rec0, rel_u0, dst)
    if bad0 or bad1: raise SystemExit('%d / %d relocation sites refused' % (bad0, bad1))
    for i, s in enumerate(segs):
        for j, t in enumerate(segs):
            if i < j and dst[i] < dst[j] + t['size'] and dst[j] < dst[i] + s['size']: raise SystemExit('segments 0x%x and 0x%x overlap at their new VAs' % (s['gpu'], t['gpu']))
    nseg = [dict(s, gpu=d, body=bytes(b)) for s, d, b in zip(segs, dst, bodies)]
    # the relocation check: every address word of the original layout that names a moved segment names it at its new VA (vacheck; round 14 D1)
    recs_o, recs_n = ([rec1] if a.one else [rec1, rec0]), ([nrec1] if a.one else [nrec1, nrec0])
    vf, vc = V.check(nseg, recs_n, V.load_except(a.exc) if a.exc else None, (segs, recs_o, {s['gpu']: d for s, d in zip(segs, dst) if s['gpu'] != d}) if moved else None)
    vbad = V.refusals(vf)
    vrep = V.report(vf, vc, brief=True)
    if vbad:
        print('\n'.join(vrep)); raise SystemExit('%d address word(s) unrelocated or naming no staged extent: not built' % len(vbad))
    filled = []
    for path, va in a.fill:
        va = int(va, 0)
        src = [s for s in V.load_rpl(path)[0] if s['gpu'] == va]
        me = [s for s in nseg if s['gpu'] == va]
        if not src or not me or src[0]['size'] != me[0]['size']: raise SystemExit('--fill %s 0x%x: no segment of the same extent in both' % (path, va))
        me[0].update(body=src[0]['body'], start=src[0]['start'], kind=src[0]['kind'] if src[0]['body'] else G.K_ZERO, why=me[0]['why'] + '; bytes of ' + os.path.basename(path))
        filled.append('%x (%x bytes at +%x)' % (va, len(src[0]['body']), src[0]['start']))
    added = []
    for path in a.extents:
        for e in V.load_rpl(path)[0]:
            hit = [s for s in nseg if s['gpu'] < e['gpu'] + e['size'] and e['gpu'] < s['gpu'] + s['size']]
            if hit and (len(hit) > 1 or hit[0]['gpu'] != e['gpu'] or hit[0]['size'] != e['size']): raise SystemExit('--extents %s: 0x%x+0x%x overlaps 0x%x+0x%x' % (path, e['gpu'], e['size'], hit[0]['gpu'], hit[0]['size']))
            if not hit:
                nseg.append(dict(gpu=e['gpu'], size=e['size'], kind=G.K_ZERO, start=0, body=b'', call=0, why='union extent of ' + os.path.basename(path) + ': zero'))
                added.append('%x+%x' % (e['gpu'], e['size']))
    order = sorted(range(len(nseg)), key=lambda i: nseg[i]['gpu'])
    nseg = [nseg[i] for i in order]
    os.makedirs(a.outdir, exist_ok=True)
    base = os.path.join(a.outdir, a.name)
    open(base + '.set', 'wb').write(G.pack(nrec1, nseg, []))
    open(base + '.pre.bin', 'wb').write(nrec0)
    nrt0 = dst[seg_of(segs, rt0)] + rt0 - segs[seg_of(segs, rt0)]['gpu']
    nrt1 = dst[seg_of(segs, rt1)] + rt1 - segs[seg_of(segs, rt1)]['gpu']
    l0, l1 = segs[seg_of(segs, rt0)]['size'], segs[seg_of(segs, rt1)]['size']
    w, h = struct.unpack_from('<II', rec1, 0x498)
    px = open(os.path.join(a.scene, 'rt-color0.bin'), 'rb').read()[:w * h * 4]
    open(base + '.set.rgba', 'wb').write(rgba_file(w, h, px))
    open(base + '.set.exp', 'wb').write(exp_file(nrt1, l1, w, h))
    own = [] if all(in_arena(s['gpu'], s['size']) for s in nseg) else ['--own-buffer']
    pre = [] if a.one else ['--pre', base + '.pre.bin', hex(nrt0), hex(l0)]
    cmd = [a.rpl2bridge, base + '.set', a.outdir, a.name, '--any-value'] + own + ['--rt', hex(nrt1), hex(l1)] + pre + ['exp', 'rgba']
    rc = subprocess.call(cmd)
    L = ['%s: %s (%s)' % (a.name, a.scene, 'form b, --map ' + a.map if a.map else 'form a, Apple VAs'),
         ('ONE record: 1 = blur alone (target 0x%x -> 0x%x, 0x%x bytes; the source target 0x%x -> 0x%x is staged, record 0 does not run), %dx%d' % (rt1, nrt1, l1, rt0, nrt0, w, h)) if a.one else
         'records: 0 = source pass (target 0x%x -> 0x%x, 0x%x bytes), 1 = blur (target 0x%x -> 0x%x, 0x%x bytes), %dx%d' % (rt0, nrt0, l0, rt1, nrt1, l1, w, h),
         'segments %d, sites %d (+%d code-heap ESL pairs), dropped %d unnamed zero pools outside the arena: %s' % (len(nseg), len(rels), len(extra), len(dropped), ' '.join('%x+%x' % (s['gpu'], s['size']) for s in dropped)),
         'staging: %s' % ('own buffer' if own else 'arena'), 'moved: ' + (' '.join('%x->%x' % kv for kv in sorted(moved.items())) or 'none'),
         'code-heap pairs relocated: ' + (' '.join('seg%x+%x->%x' % (segs[si]['gpu'], o, t) for si, o, _, t in extra) or 'none'),
         'filled from other jobs: ' + (' '.join(filled) or 'none'), 'union extents added (zero): ' + (' '.join(added) or 'none'), 'rpl2bridge rc %d' % rc] + vrep
    for s in nseg: L.append('  seg %-12x %-7x kind %d data %-6x %s' % (s['gpu'], s['size'], s['kind'], len(s['body']), s['why']))
    open(base + '.txt', 'w').write('\n'.join(L) + '\n')
    print('\n'.join(L[:10]))
    sys.exit(rc)


if __name__ == '__main__':
    main()

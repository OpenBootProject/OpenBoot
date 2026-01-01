#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen inventory: walk every render scene of the three capture corpora and write TSV histograms.

usage: inventory.py [--out DIR] [--jobs N] [scene dir ...]
default out: inventory
writes scenes.tsv blocks.tsv ppp.tsv objects.tsv
"""
import os, sys, struct, collections, argparse
try:
    from . import capture, walk, scenecache
except ImportError:                        # run as a script from tools/agxgen
    import capture, walk, scenecache
OUT = 'inventory'


def scene_dirs(ids=None):
    """(corpus id, dir) of every candidate render scene: names starting with r; scenes without a render record are reported as such.
    Corpora: `ids`, else AGXGEN_CORPORA / AGXGEN_ALL_CORPORA when set, else all three (scenecache.py)"""
    return scenecache.scene_dirs(ids if ids is not None else scenecache.selection(default=scenecache.ALL_IDS))


def nonzero_bytes(scene, a):
    n = 0
    step = 1 << 24
    for o in range(0, a.size, step):
        b = scene.read(a.gpu + o, min(step, a.size - o))
        if b: n += len(b) - b.count(0)
    return n


def reached(scene, rec, w):
    """{alloc role: (Alloc, [source strings])} reached from the user block (u64 pointer fields), the stream, the PPP pairs and the trailer"""
    out = {}
    def add(va, src):
        a = scene.alloc_at(va)
        if a is None: return
        out.setdefault(a.role, (a, []))[1].append(src)
    u = rec.user
    for o in range(0, len(u) - 7, 8):
        v = struct.unpack_from('<Q', u, o)[0]
        if 0x10000 <= v < (1 << 41): add(v, 'user+0x%x' % o)
    for k, (blk, r) in enumerate(w.pairs if w else []):
        add(r.va, 'pair%d@0x%x' % (k, blk.offset))
    for k, (va, sid, bpp, fmt) in enumerate(rec.rts):
        add(va, 'trailer.rt%d' % k)
    return out


def process(args):
    cid, d = args
    res = dict(scene=os.path.basename(d), corpus=cid, passes=0, length='', types={}, status='', blocks=[], ppp=[], objects=[])
    try:
        s = capture.Scene(d)
    except Exception as e:
        res['status'] = 'load error: %r' % e
        return res
    try:
        if not s.records:
            res['status'] = 'no render record in the capture'
            return res
        res['passes'] = len(s.records)
        lens = []; types = collections.Counter(); status = []
        for rec in s.records:
            w = None
            try:
                w = walk.walk_record(s, rec)
                lens.append(str(w.length_words))
                types.update(b.type for b in w.blocks)
                for b in w.blocks:
                    if b.type != 0: res['blocks'].append((b.key, len(b.words)))
                for blk, r in w.pairs:
                    res['ppp'].append((r.header, r.size, r.sym[0] if r.sym else None, r.readable))
                status.append('ok')
            except walk.UnknownBlock as e:
                w = e.walk
                lens.append(str(w.length_words if w else 0))
                status.append('walk error: %s' % e)
            for role, (a, srcs) in sorted(reached(s, rec, w).items()):
                res['objects'].append((rec.index, a.role, a.gpu, a.size, nonzero_bytes(s, a), ','.join(srcs), 'pool' if a.is_pool else '-'))
        res['length'] = ','.join(lens)
        res['types'] = dict(types)
        res['status'] = ';'.join(status)
    except Exception as e:
        res['status'] = 'error: %r' % e
    finally:
        s.close()
    return res


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('scenes', nargs='*')
    a = ap.parse_args(argv)
    if a.scenes:
        jobs = [('?', os.path.abspath(d)) for d in a.scenes]
    else:
        jobs = scene_dirs()
    import multiprocessing
    with multiprocessing.Pool(a.jobs) as p:
        results = p.map(process, jobs, chunksize=4)
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, 'scenes.tsv'), 'w') as f:
        f.write('scene\tcorpus\tpasses\tstream_words\tblocks_ppp_pair\tbarrier\tvdm_state\tindex_list\ttessellate\tend\tstatus\n')
        for r in results:
            t = r['types']
            f.write('%s\t%s\t%d\t%s\t%s\t%s\n' % (r['scene'], r['corpus'], r['passes'], r['length'],
                    '\t'.join(str(t.get(k, 0)) for k in (0, 1, 2, 3, 5, 6)), r['status']))
    hb = collections.defaultdict(lambda: [collections.Counter(), set(), []])
    hp = collections.defaultdict(lambda: [0, collections.Counter(), []])
    for r in results:
        seen = set()
        for key, n in r['blocks']:
            e = hb[(key, n)]
            if (key, n) not in seen:
                seen.add((key, n)); e[1].add(r['scene'])
                if len(e[2]) < 3: e[2].append(r['scene'])
        seen = set()
        for hdr, size, role, ok in r['ppp']:
            e = hp[(hdr, size)]
            e[0] += 1; e[1][role or '-'] += 1
            if (hdr, size) not in seen:
                seen.add((hdr, size))
                if len(e[2]) < 3: e[2].append(r['scene'])
    cnt = collections.Counter()
    for r in results:
        for key, n in r['blocks']: cnt[(key, n)] += 1
    with open(os.path.join(a.out, 'blocks.tsv'), 'w') as f:
        f.write('header_masked\twords\tblocks\tscenes\texamples\n')
        for (key, n), e in sorted(hb.items(), key=lambda kv: (kv[0][0] >> 29, kv[0][0], kv[0][1])):
            f.write('%08x\t%d\t%d\t%d\t%s\n' % (key, n, cnt[(key, n)], len(e[1]), ','.join(e[2])))
    with open(os.path.join(a.out, 'ppp.tsv'), 'w') as f:
        f.write('record_header\tsize_words\tcount\trole\texamples\n')
        for (hdr, size), e in sorted(hp.items(), key=lambda kv: (-kv[1][0], kv[0][0] if kv[0][0] is not None else -1, kv[0][1])):
            hs = '%08x' % hdr if hdr is not None else 'unreadable'
            f.write('%s\t%d\t%d\t%s\t%s\n' % (hs, size, e[0], ';'.join('%s:%d' % kv for kv in sorted(e[1].items())), ','.join(e[2])))
    with open(os.path.join(a.out, 'objects.tsv'), 'w') as f:
        f.write('scene\tpass\trole\tgpu_va\tsize\tnonzero_bytes\treached_from\tpool\n')
        for r in results:
            for (p, role, va, size, nz, src, pool) in r['objects']:
                f.write('%s\t%d\t%s\t%x\t%x\t%d\t%s\t%s\n' % (r['scene'], p, role, va, size, nz, src, pool))
    ok = sum(1 for r in results if r['status'] and all(x == 'ok' for x in r['status'].split(';')))
    print('scenes %d, walked ok %d, others:' % (len(results), ok))
    for r in results:
        if r['status'] != 'ok': print(' ', r['corpus'], r['scene'], r['status'])
    return 0


if __name__ == '__main__':
    sys.exit(main())

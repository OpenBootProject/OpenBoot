#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen M2 report data: the inventory tables behind m2-report.md.

    python3 -m tools.agxgen.m2report [--out DIR]

writes DIR/m2-fields.tsv (every non-default field of r2_t0 and r_tri with its source tag), m2-bytecov.tsv (non-zero bytes of the capture reproduced, by role),
m2-container-compare.tsv (the generated gen_rtri against the proven g12_rtri: bytes by class per segment, user-block fields, sites) and prints the numbers the report quotes.
"""
import argparse
import collections
import os
import sys

try:
    from . import blobstore, build as B, bytecov, cmpset, container as C, decode, pack, scenecache, scenedesc
except ImportError:
    import blobstore, bytecov, cmpset, decode, pack, scenecache, scenedesc
    import build as B
    import container as C

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = 'inventory'
PROVEN = './scratch/agxcap-m5-2026-11-20/replay12/g12_rtri'


def _case(name, store):
    d = scenedesc.load(os.path.join(HERE, 'scenes', name + '.json'))
    s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
    cap = decode.decode_pass(s, canonical=True)
    b = B.build(d, store, ctx=B.ctx_of(cap))
    return b, s, cap


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=OUT)
    a = ap.parse_args(argv)
    os.makedirs(a.out, exist_ok=True)
    st = blobstore.Store().load()
    f = open(os.path.join(a.out, 'm2-fields.tsv'), 'w')
    g = open(os.path.join(a.out, 'm2-bytecov.tsv'), 'w')
    f.write('scene\tobject\tfield\tsource\n')
    g.write('scene\trole\tnonzero\treproduced\tpercent\tunproduced_class\n')
    for name in ('r2_t0', 'r_tri'):
        b, s, cap = _case(name, st)
        tags = b.tags_of()
        for (path, nm), t in sorted(tags.items()):
            f.write('%s\t%s\t%s\t%s\n' % (name, path, nm, t))
        cnt = b.field_counts()
        print('%s: leaf fields %d: %s; donor %s, %d candidates with the same key' % (name, sum(cnt.values()), dict(cnt), b.donor, len(b.candidates)))
        cov = bytecov.coverage(b, s, cap.rolemap)
        for role, r in cov.roles.items():
            cls = ','.join(sorted({c for _, _, c in r['runs']}))
            g.write('%s\t%s\t%d\t%d\t%.1f\t%s\n' % (name, role, r['nonzero'], r['reproduced'], 100.0 * r['reproduced'] / r['nonzero'] if r['nonzero'] else 100.0, cls))
        n, k = cov.total()
        print('%s: %d of %d non-zero pass bytes reproduced (%.1f%%)' % (name, k, n, 100.0 * k / n))
    f.close()
    g.close()
    b, s, cap = _case('r_tri', st)
    pk = pack.make_container(b, 'gen_rtri')
    proven = C.Container.read(PROVEN + '.rpl', strict=False)
    written = {}
    for r, w in pk.pools.written.items():
        seg = [x for x in pk.container.segments if x.gpu == pk.addr_map[r]][0]
        written[seg.gpu] = bytes(w[:seg.size]) + bytes(max(0, seg.size - len(w)))
    cm = cmpset.compare(pk.container, proven, s, written)
    with open(os.path.join(a.out, 'm2-container-compare.tsv'), 'w') as h:
        h.write('kind\tsegment\tgpu\tclass\toffset\tlength\n')
        for sg in cm.segments:
            for cls, runs in sorted(sg['runs'].items()):
                for off, n in runs:
                    h.write('bytes\t%d\t0x%x\t%s\t0x%x\t0x%x\n' % (sg['index'], sg['gpu'], cls, off, n))
        for fld, x, y in cm.user:
            h.write('user\t-\t-\t%s\t%s\t%s\n' % (fld, x, y))
        for key in ('proven_only', 'gen_only', 'both'):
            for k in cm.sites[key]:
                h.write('site_%s\t%d\t-\t%s\t0x%x\t%s seg%s+0x%x\n' % (key, k[0], k[2], k[1], k[2], k[3], k[4]))
    print('\n'.join(cmpset.report(cm)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

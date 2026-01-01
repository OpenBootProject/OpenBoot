#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Unknown-field report for the VDM stream and PPP structs: every field with status U or H, the distinct values it takes over the capture
corpora with scene counts and up to 5 example scenes per value.

    python3 tools/agxgen/unknowns.py [--corpus 1|2|3 ...] [--tsv PATH]

TSV columns: struct field status start size n_values total_scenes value scenes example_scenes
(one row per value; a struct reached from several parents, e.g. FragmentFace as front and back face, is one row set: the front/back values are pooled).
A scene counts once per value even if several corpora hold it.
"""
import argparse
import collections
import os
import sys

try:
    from . import scenecache, stream, ppp
    from .gen import agx3_pack as P
except ImportError:
    import scenecache, stream, ppp
    from gen import agx3_pack as P

DEFAULT_CORPORA = ['3', '1', '2']       # used when neither --corpus nor AGXGEN_CORPORA / AGXGEN_ALL_CORPORA is given
DEFAULT_TSV = 'inventory/unknown-stream-ppp.tsv'

ROOTS = ['PppPair', 'Barrier', 'Terminator', 'VdmStateHeader', 'VdmRestartIndex', 'VdmVertexShader', 'VdmTessellation', 'VdmMeshState',
         'IndexListHeader', 'IndexBuffer', 'IndexCount', 'IndexInstances', 'IndexStart', 'IndexIndirect', 'IndexExtra', 'IndexTrailer',
         'MeshLaunch', 'Tessellate'] + sorted(set(ppp.RECORDS.values()))


def reachable():
    seen, todo = [], list(ROOTS)
    while todo:
        n = todo.pop(0)
        if n in seen: continue
        seen.append(n)
        for f in P.STRUCTS[n].fields():
            if f['kind'] == 'struct': todo.append(f['struct'])
    return seen


def uh_fields():
    """{(struct, field): meta} for every U/H field of the stream and PPP structs"""
    out = {}
    for n in reachable():
        for f in P.STRUCTS[n].fields():
            if f['kind'] != 'struct' and f['status'] in ('U', 'H'):
                out[(n, f['name'])] = f
    return out


def _key(v):
    if isinstance(v, (list, tuple)): return tuple(_key(x) for x in v)
    if isinstance(v, P.Sym): return str(v)
    return v


def walk_obj(obj, sink):
    cls = type(obj)
    for f in cls.fields():
        v = getattr(obj, f['name'])
        if f['kind'] == 'struct':
            for o in (v if f['count'] else [v]): walk_obj(o, sink)
        elif f['status'] in ('U', 'H'):
            sink((cls.__name__, f['name']), _key(v))


skipped = []     # (corpus id, scene, reason) of the scenes the last collect() could not use


def collect(corpora):
    """{(struct, field): {value: set(scenes)}}, scene names seen; the scenes that failed to load or hold no render record are listed in `skipped` (and printed by main)"""
    vals = collections.defaultdict(lambda: collections.defaultdict(set))
    scenes = set()
    skipped.clear()
    for cid, d in scenecache.scene_dirs(corpora):
        try:
            s = scenecache.load(d)
        except Exception as e:           # a scene that does not load is reported, never skipped silently
            skipped.append((cid, os.path.basename(d), '%s: %s' % (type(e).__name__, e)))
            continue
        if not s.records:
            skipped.append((cid, os.path.basename(d), 'no render record' + (' (known: %s)' % scenecache.CANNOT_LOAD[(cid, s.name)] if (cid, s.name) in scenecache.CANNOT_LOAD else '')))
            continue
        scenes.add(s.name)
        for r in s.records:
            ps = stream.decode_stream(s, r)
            sink = lambda k, v, nm=s.name: vals[k][v].add(nm)
            for b in ps.blocks:
                for p in b.parts: walk_obj(p, sink)
                if b.record is not None: walk_obj(b.record, sink)
    return vals, scenes


def fmt(v):
    if isinstance(v, bool): return str(v)
    if isinstance(v, int): return '0x%x' % v
    if isinstance(v, tuple): return '[' + ','.join(fmt(x) for x in v) + ']'
    return str(v)


def rows(vals, scenes):
    meta = uh_fields()
    out = []
    for k in sorted(meta):
        f = meta[k]
        d = vals.get(k, {})
        nv = len(d)
        for v, sc in sorted(d.items(), key=lambda t: (-len(t[1]), str(t[0]))):
            out.append((k[0], k[1], f['status'], f['start'], f['size'], nv, len(scenes), fmt(v), len(sc), ','.join(sorted(sc)[:5])))
        if not d:
            out.append((k[0], k[1], f['status'], f['start'], f['size'], 0, len(scenes), '(never decoded)', 0, ''))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--corpus', action='append', choices=sorted(scenecache.ROOTS), help='corpus to scan (default: AGXGEN_CORPORA / AGXGEN_ALL_CORPORA when set, else all three)')
    ap.add_argument('--tsv', default=DEFAULT_TSV)
    a = ap.parse_args(argv)
    vals, scenes = collect(a.corpus or (scenecache.selection() if scenecache.explicit() else DEFAULT_CORPORA))
    rs = rows(vals, scenes)
    os.makedirs(os.path.dirname(os.path.abspath(a.tsv)), exist_ok=True)
    with open(a.tsv, 'w') as f:
        f.write('struct\tfield\tstatus\tstart\tsize\tn_values\ttotal_scenes\tvalue\tscenes\texample_scenes\n')
        for r in rs: f.write('\t'.join(str(x) for x in r) + '\n')
    const = sorted({(r[0], r[1], r[2]) for r in rs if r[5] <= 1})
    var = sorted({(r[0], r[1], r[2], r[5]) for r in rs if r[5] > 1})
    for cid, nm, why in skipped:
        print('SKIPPED corpus %s scene %s: %s' % (cid, nm, why), file=sys.stderr)
    print('%d scenes; %d U/H fields: %d constant in the corpus, %d varying' % (len(scenes), len(const) + len(var), len(const), len(var)))
    print('varying:')
    for s, f, st, n in var: print('  %-18s %-22s %s %d values' % (s, f, st, n))
    print('constant:')
    for s, f, st in const: print('  %-18s %-22s %s' % (s, f, st))
    print('wrote', a.tsv)
    return 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Which fields of the decoded structs vary over the capture corpus, and which are constant.

    python3 -m tools.agxgen.varying [--tsv PATH]       (default: the inventory directory of the agxgen working notes)

`fields(passes)` pools every struct instance of every decoded pass (stream blocks and PPP records, submit header / user block / trailer, descriptor objects) by
(struct name, field name) and returns {(struct, field): {value key: [scene names]}} (leaf fields only; a nested struct is counted under its own name, whatever
parent it sits in; array elements are pooled).  The TSV lists the fields that take more than one value: struct, field, status, number of distinct values, example
scenes (up to 5, one value per scene, most frequent values first).  Every other field is constant over the corpus and carries that constant as its XML default
(setdefaults rule of the m1 fix pass; structs that occur in fewer than 10 scenes get none).
"""
import collections
import os
import sys

try:
    from . import packrt
except ImportError:
    import packrt

DEFAULT_TSV = 'inventory/varying-fields.tsv'


def _key(v):
    if isinstance(v, packrt.Sym):
        return ('sym', v.role, v.offset)
    if isinstance(v, packrt.RawFloat):
        return ('rawf', v.bits)
    if isinstance(v, (list, tuple)):
        return tuple(_key(x) for x in v)
    if isinstance(v, float):
        try:
            return ('f32', packrt._fbits(v))
        except ValueError:
            return ('f64', repr(v))
    return v


def objects_of(p):
    """every struct object of a decoded Pass: [(context, object)]"""
    out = [('submit.header', p.submit.header), ('submit.user', p.submit.user), ('submit.trailer_header', p.submit.trailer_header)]
    out += [('submit.entry', e) for e in p.submit.entries]
    for b in p.stream.blocks:
        out += [('stream.' + type(q).__name__, q) for q in b.parts]
        if b.record is not None:
            out.append(('record.' + type(b.record).__name__, b.record))
    out += [('obj.' + o.kind, o.value) for o in p.objects]
    return out


def walk(obj, sink):
    """sink(struct name, field meta, key of the value) for every non-struct field of obj and of the structs nested in it"""
    cls = type(obj)
    for f in cls.fields():
        v = getattr(obj, f['name'])
        if f['kind'] == 'struct':
            for o in (v if f['count'] else [v]):
                walk(o, sink)
        else:
            sink(cls.NAME, f, _key(v))


def fields(passes):
    """passes: iterable of (scene name, Pass).  -> ({(struct, field): {key: set(scenes)}}, {struct: set(scenes)}, {(struct, field): meta})"""
    vals = collections.defaultdict(lambda: collections.defaultdict(set))
    occurs = collections.defaultdict(set)
    meta = {}
    for name, p in passes:
        for ctx, o in objects_of(p):
            occurs[type(o).NAME].add(name)

            def sink(sn, f, k, name=name):
                vals[(sn, f['name'])][k].add(name)
                meta[(sn, f['name'])] = f
            walk(o, sink)
    return vals, occurs, meta


def varying_rows(passes):
    vals, occurs, meta = fields(passes)
    rows = []
    for (sn, fn), d in sorted(vals.items()):
        if len(d) <= 1:                  # one value (one array pattern) in every instance: constant over the corpus
            continue
        ex = []
        for k, sc in sorted(d.items(), key=lambda t: (-len(t[1]), str(t[0]))):
            ex.append(sorted(sc)[0])
            if len(ex) == 5:
                break
        rows.append((sn, fn, meta[(sn, fn)]['status'], len(d), ','.join(ex)))
    return rows


def write_tsv(passes, path=DEFAULT_TSV):
    rows = varying_rows(passes)
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, 'w') as f:
        f.write('struct\tfield\tstatus\tdistinct_values\texample_scenes\n')
        for r in rows:
            f.write('\t'.join(str(x) for x in r) + '\n')
    return rows


def main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--tsv', default=DEFAULT_TSV)
    a = ap.parse_args(argv)
    try:
        from . import scenecache, decode
    except ImportError:
        import scenecache, decode
    ps = []
    for cid, s in scenecache.iter_scenes():
        for r in s.records:
            ps.append((s.name, decode.decode_pass(s, r)))
    rows = write_tsv(ps, a.tsv)
    print('%d passes, %d varying fields, wrote %s' % (len(ps), len(rows), a.tsv))
    return 0


if __name__ == '__main__':
    sys.exit(main())

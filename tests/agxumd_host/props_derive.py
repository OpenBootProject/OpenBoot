#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Derive the per-pass compiler inputs of agxumd_props from Apple's compile output of each corpus scene.

Input: the compile caches of the 271 corpus scenes (default ./scratch/agx3corpus-cache and agx3corpus-cache3; one JSON per scene, blobs[].meta holds the Mach-O
sections of Apple's AGX compiler reply as hex).  The driver (AGXMetalG17X ProgramVariant ctor) reads its stage inputs from section
__GPU_METADATA/__vertex|__fragment (root FlatBuffer table, field 0, "common info"):
  id 41 -> variant+0x54c  frame bytes per thread, no call levels      id 14 -> +0x550 (+ additional spill bytes)  frame bytes per thread, one call level
  id 31 -> +0x554                                                    id 42 -> +0x570, id 38 -> +0x574   (stack bytes: base, per call level)
  fragment: root field 2 ("fragment info"), id 0 -> variant+0x1004
stage inputs (maxCallStackDepth = d, default 1):
  scratch = max(id41 + (id14 - id41) * d, id31)        (the term pipeline+0x450 of linked functions is 0)
  t438    = id42 + id38 * d
Output: data/props_derived.tsv  (scene ok|none vertex_scratch vertex_t438 frag_scratch frag_t438 frag_1004)
Usage: props_derive.py [cache_dir ...]
"""
import glob, json, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))


def table_fields(b, p):
    vt = p - struct.unpack_from('<i', b, p)[0]
    vsize = struct.unpack_from('<H', b, vt)[0]
    out = {}
    for i in range((vsize - 4) // 2):
        o = struct.unpack_from('<H', b, vt + 4 + 2 * i)[0]
        if o and p + o + 4 <= len(b):
            out[i] = p + o
    return out


def metadata(meta, sec):
    v = meta.get('__GPU_METADATA/' + sec)
    if not v:
        return None
    b = bytes.fromhex(v)
    root = struct.unpack_from('<I', b, 0)[0]
    res = {}
    for i, a in table_fields(b, root).items():
        try:
            t = a + struct.unpack_from('<I', b, a)[0]
            res[i] = {j: struct.unpack_from('<I', b, aa)[0] for j, aa in table_fields(b, t).items()}
        except struct.error:
            pass
    return res


def stage(o, depth=1):
    c = (o or {}).get(0, {})
    g = lambda i: c.get(i, 0)
    scratch = max((g(41) + (g(14) - g(41)) * depth) & 0xffffffff, g(31))
    return scratch, (g(42) + g(38) * depth) & 0xffffffff


def main(dirs):
    names = [l.split()[0] for l in open(os.path.join(HERE, 'data/props_corpus.tsv')) if not l.startswith('#')]
    have = {}
    for d in dirs:
        for f in sorted(glob.glob(d + '/*.json')):
            have.setdefault(os.path.basename(f)[:-5], f)
    with open(os.path.join(HERE, 'data/props_derived.tsv'), 'w') as out:
        out.write('# scene ok|none vertex_scratch vertex_t438 frag_scratch frag_t438 frag_1004  (props_derive.py, Apple compile output; none = no user shader compiled)\n')
        for n in names:
            vs = fs = None
            if n in have:
                for bl in json.load(open(have[n]))['blobs']:
                    m = bl.get('meta') or {}
                    if bl['kind'] == 'vertex' and vs is None:
                        vs = metadata(m, '__vertex')
                    if bl['kind'] == 'fragment' and fs is None:
                        fs = metadata(m, '__fragment')
            if vs is None and fs is None:
                out.write('%s none 0 0 0 0 0\n' % n)
                continue
            vu, vt = stage(vs)
            fu, ft = stage(fs)
            out.write('%s ok %d %d %d %d %d\n' % (n, vu, vt, fu, ft, (fs or {}).get(2, {}).get(0, 0)))


if __name__ == '__main__':
    main(sys.argv[1:] or ['./scratch/agx3corpus-cache', './scratch/agx3corpus-cache3'])

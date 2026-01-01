#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""which BOUND features co-occur in one buildable key class: inventory/m4-bound-pairs.tsv (a zero entry = a combination of two bound features no donor has = tier C material)

    python3 -m tools.agxgen.m4.matrix [--out DIR]
"""
import argparse
import collections
import itertools
import json
import os

from tools.agxgen import blobstore
from tools.agxgen.m4 import probe, reach

FEATURES = ['blend', 'write mask', 'depth32f', 'depth16', 'stencil', 'msaa2', 'msaa4', 'msaa8', 'mrt4', 'texture', 'alpha-to-coverage', 'colour not rgba8', 'indexed', 'strip', 'lines / points', 'instanced vs',
            'indirect', '2+ draws', 'depth only', 'depth output', 'vs not vs_main']


def features(d):
    f = set()
    info = blobstore.passinfo_of(d)
    for p in info['pipelines']:
        if p['name'] not in info['used_pipelines']:
            continue
        for c in p['colors']:
            if (c.get('blend') or {}).get('enabled'):
                f.add('blend')
            if c.get('write_mask') not in ('rgba', None):
                f.add('write mask')
        if p['a2c']:
            f.add('alpha-to-coverage')
        if p['fs_name'] == 'fs_depthout':
            f.add('depth output')
        if p['fs_name'] and p['fs_name'].startswith('fs_tex'):
            f.add('texture')
        if p['vs_name'] in ('vs_inst', 'vs_binst'):
            f.add('instanced vs')
        if p['vs_name'] != 'vs_main':
            f.add('vs not vs_main')
    t = d['targets']
    dep = (t.get('depth') or {}).get('format')
    if dep in ('depth32_float', 'depth32_float_stencil8'):
        f.add('depth32f')
    if dep == 'depth16_unorm':
        f.add('depth16')
    if t.get('stencil'):
        f.add('stencil')
    col = t.get('color') or []
    if not col:
        f.add('depth only')
    else:
        s = col[0]['samples']
        if s > 1:
            f.add('msaa%d' % s)
        if len(col) == 4:
            f.add('mrt4')
        if any(c['format'] != 'rgba8_unorm' for c in col):
            f.add('colour not rgba8')
    for x in d.get('draws') or []:
        if x['kind'] == 'draw_indexed':
            f.add('indexed')
        if x.get('indirect'):
            f.add('indirect')
        if x.get('primitive') in ('triangle_strip', 'line_strip'):
            f.add('strip')
        if x.get('primitive') in ('lines', 'line_strip', 'points'):
            f.add('lines / points')
    if len(d.get('draws') or []) >= 2:
        f.add('2+ draws')
    return f


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=reach.INV)
    a = ap.parse_args(argv)
    gen = [n for n in probe.generated_scenes() if probe.scene_dict(n).get('draws')]
    classes = collections.defaultdict(list)
    for n in gen:
        d = probe.scene_dict(n)
        classes[blobstore.scene_key(d, None)].append(n)
    feats = {k: features(probe.scene_dict(v[0])) for k, v in classes.items()}
    pair = collections.Counter()
    for fs in feats.values():
        for x, y in itertools.combinations(sorted(fs), 2):
            pair[(x, y)] += 1
    single = collections.Counter(x for fs in feats.values() for x in fs)
    p = os.path.join(a.out, 'm4-bound-pairs.tsv')
    with open(p, 'w') as f:
        f.write('# key classes with draws that the builder generates: %d\n' % len(classes))
        f.write('feature\t' + '\t'.join(FEATURES) + '\n')
        for x in FEATURES:
            f.write(x + '\t' + '\t'.join(str(single[x]) if x == y else str(pair[tuple(sorted((x, y)))]) for y in FEATURES) + '\n')
        zero = [(x, y) for x, y in itertools.combinations(FEATURES, 2) if single[x] and single[y] and not pair[tuple(sorted((x, y)))]]
        f.write('\n# pairs of features that both exist alone but never together in one key class (%d):\n' % len(zero))
        for x, y in zero:
            f.write('# %s + %s\n' % (x, y))
    print(p, len(classes), 'classes', len(zero), 'zero pairs')


if __name__ == '__main__':
    main()

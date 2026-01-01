#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""reach: which combinations can be built from the blob store today.

    python3 -m tools.agxgen.m4.reach [--out DIR]       writes inventory/m4-reach.tsv (one row per key class) and inventory/m4-reach-mutations.tsv (one row per property experiment)

A blob store scene is a DONOR for a description when `blobstore.scene_key` of both are equal (samples, per-target format / load / store / resolve, earlier pass, draws, pipelines
(vs / fs source hashes, formats, blend, write mask, depth / stencil format, samples, a2c, layout), draw count, draw kinds, vertex-data regime).  Everything NOT in the key is "free" by
construction; here each free property is checked by an experiment: take every captured scene the builder generates, change ONLY that property, build, compare the store items of the
build with the unmodified one (`probe.blob_signature`).
"""
import argparse
import collections
import json
import os
import sys

from tools.agxgen import blobstore
from tools.agxgen.m4 import mutate, probe

INV = 'inventory'


def key_parts(d):
    """(pass key dict, pipelines list, ndraws, dkinds, regime) of a description dict"""
    k = json.loads(blobstore.scene_key(d, None if True else None))
    return k


def pipeline_label(p):
    c = p['colors']
    bl = ','.join(('B' if (x.get('blend') or {}).get('enabled') else '-') + (x.get('write_mask') or '') for x in c)
    return '%s/%s%s%s%s' % (p['vs_name'], p['fs_name'], ' d=' + p['depth_format'] if p['depth_format'] else '', ' s=' + p['stencil_format'] if p['stencil_format'] else '', ' [%s]' % bl if bl else '')


def census():
    """distinct pipelines, pass-program keys and scene keys over the 271 scenes, with the GENERATED subset"""
    gen = set(probe.generated_scenes())
    names = sorted(f[:-5] for f in os.listdir(probe.SCENES) if f.endswith('.json'))
    pipes, passes, pairs, skeys = collections.defaultdict(set), collections.defaultdict(set), collections.defaultdict(set), collections.defaultdict(list)
    for n in names:
        d = probe.scene_dict(n)
        pol = probe.policy_of_dict(d)
        info = blobstore.passinfo_of(d)
        pk = blobstore.pass_program_key(d)
        passes[pk].add(n)
        for p in info['pipelines']:
            if p['name'] not in info['used_pipelines']:
                continue
            ident = json.dumps({k: p.get(k) for k in ('kind', 'vs', 'fs', 'sample_count', 'a2c', 'vertex_layout', 'mesh', 'tess', 'colors', 'depth_format', 'stencil_format')}, sort_keys=True)
            pipes[ident].add(n)
            pairs[(ident, pk)].add(n)
        skeys[blobstore.scene_key(d, pol)].append(n)
    return dict(names=names, gen=gen, pipes=pipes, passes=passes, pairs=pairs, skeys=skeys)


def run_experiments(names=None, progress=False):
    """[(scene, mutation, status, detail, donor)] for every GENERATED scene with draws and every mutation that applies"""
    out = []
    for n in names or [x for x in probe.generated_scenes() if probe.scene_dict(x).get('draws')]:
        d0 = probe.scene_dict(n)
        st, det, donor, sig = probe.try_build(d0)
        if st != 'OK':
            out.append((n, '<base>', st, det, donor))
            continue
        for m, _, _ in mutate.MUTATIONS:
            x = mutate.apply(d0, m)
            if x is None:
                continue
            s2, det2, dn2, sig2 = probe.try_build(x, sig)
            out.append((n, m, s2, det2, dn2))
        if progress:
            sys.stderr.write('.')
    return out


def feature_of(detail):
    return detail.split('[')[-1].rstrip(']') if '[' in detail else detail[:60]


def summarize(rows):
    """{mutation: Counter(status)}, plus refusal reasons"""
    c = collections.defaultdict(collections.Counter)
    why = collections.defaultdict(collections.Counter)
    for n, m, s, det, dn in rows:
        c[m][s] += 1
        if s in ('REFUSED', 'ERROR'):
            why[m][('no key: ' + det.split('"dkinds"')[0][:0] + 'the store has no pass with this key') if det.startswith('the blob store has no pass') else det[:110]] += 1
    return c, why


def classes_table(cen, rows):
    """one row per scene-key class"""
    by_scene = collections.defaultdict(dict)
    for n, m, s, det, dn in rows:
        by_scene[n][m] = s
    out = []
    for key, scs in sorted(cen['skeys'].items(), key=lambda kv: sorted(kv[1])[0]):
        k = json.loads(key)
        pk = json.loads(k['program'])
        built = [n for n in scs if n in cen['gen']]
        free, bound, refused = collections.Counter(), collections.Counter(), collections.Counter()
        for n in built:
            for m, s in by_scene[n].items():
                (free if mutate.BY_NAME[m][0] == 'free' else bound)[(m, s)] += 1
        ok_free = sorted(m for m, _, _ in mutate.MUTATIONS if mutate.BY_NAME[m][0] == 'free' and free[(m, 'OK')] and not any(free[(m, s)] for s in ('REFUSED', 'ERROR', 'OK_OTHER_ITEMS')))
        part = sorted(m for m, _, _ in mutate.MUTATIONS if mutate.BY_NAME[m][0] == 'free' and free[(m, 'OK')] and any(free[(m, s)] for s in ('REFUSED', 'ERROR', 'OK_OTHER_ITEMS')))
        ref_free = sorted(m for m, _, _ in mutate.MUTATIONS if mutate.BY_NAME[m][0] == 'free' and not free[(m, 'OK')] and any(free[(m, s)] for s in ('REFUSED', 'ERROR', 'OK_OTHER_ITEMS')))
        bound_ok = sorted(m for m, _, _ in mutate.MUTATIONS if mutate.BY_NAME[m][0] == 'bound' and bound[(m, 'OK')])
        pls = ' | '.join(pipeline_label(p) for p in k['pipelines']) if False else ''
        out.append(dict(scenes=scs, built=built, pass_key=pk, ndraws=k['ndraws'], dkinds=k['dkinds'], pipelines=k['pipelines'], ok_free=ok_free, part_free=part, refused_free=ref_free, bound_ok=bound_ok))
    return out


def fmt_pipes(pipes):
    out = []
    for p in pipes:
        cs = ','.join('%s%s%s' % (c['format'], '+blend' if (c.get('blend') or {}).get('enabled') else '', '' if c.get('write_mask') in ('rgba', None) else ':' + c['write_mask']) for c in p['colors'])
        out.append('%s/%s[%s]%s%s s%s%s' % (p.get('vs_name') or p['vs'], p.get('fs_name') or p['fs'], cs, ' D=' + p['depth_format'] if p['depth_format'] else '', ' S=' + p['stencil_format'] if p['stencil_format'] else '', p['sample_count'], ' a2c' if p['a2c'] else ''))
    return ' ; '.join(out)


def write_tables(cen, rows, outdir):
    cls = classes_table(cen, rows)
    # pipeline names are not in the scene key (hashes only): attach the names of the first scene
    p1 = os.path.join(outdir, 'm4-reach.tsv')
    with open(p1, 'w') as f:
        f.write('class\tscenes\tn_scenes\tbuildable_scenes\tsamples\tcolour (format,load,store,resolve)\tdepth\tstencil\tearlier_pass\tdraws\tdraw kinds\tpipelines (vs/fs[colour formats +blend :mask] depth stencil samples)\tFREE ok in every generated scene\tFREE ok in some\tFREE refused / other items\tBOUND experiments that happened to hit a captured key\n')
        for i, c in enumerate(cls):
            pk = c['pass_key']
            d0 = probe.scene_dict(sorted(c['scenes'])[0])
            info = blobstore.passinfo_of(d0)
            f.write('\t'.join([
                'K%03d' % i, ','.join(sorted(c['scenes'])[:6]) + (',...' if len(c['scenes']) > 6 else ''), str(len(c['scenes'])), str(len(c['built'])), str(pk['samples']),
                ' '.join('%s,%s,%s,%s' % tuple(x) for x in pk['color']) or '-', ','.join(map(str, pk['depth'])) if pk['depth'] else '-', ','.join(map(str, pk['stencil'])) if pk['stencil'] else '-',
                str(pk['earlier_render']), str(c['ndraws']), ' '.join('%s%s%s' % (k[0], '/' + k[2] if k[2] else '', '/' + str(k[3])) for k in c['dkinds'][:4]) + (' ...' if len(c['dkinds']) > 4 else ''),
                fmt_pipes(info['pipelines']) or '-', ' '.join(c['ok_free']) if c['built'] else '(not buildable)', ' '.join(c['part_free']), ' '.join(c['refused_free']), ' '.join(c['bound_ok'])]) + '\n')
    p2 = os.path.join(outdir, 'm4-reach-mutations.tsv')
    cnt, why = summarize(rows)
    with open(p2, 'w') as f:
        f.write('property experiment\thint\tbases applicable\tOK (same store items)\tOK_OTHER_ITEMS (built, another donor / other items)\tREFUSED\tERROR\tmain refusal reason\n')
        for m, h, _ in mutate.MUTATIONS:
            c = cnt[m]
            tot = sum(c.values())
            f.write('%s\t%s\t%d\t%d\t%d\t%d\t%d\t%s\n' % (m, h, tot, c['OK'], c['OK_OTHER_ITEMS'], c['REFUSED'], c['ERROR'], '; '.join('%s x%d' % kv for kv in why[m].most_common(2))))
    return p1, p2, cls


def numbers(cen):
    gen = cen['gen']
    nk = len(cen['skeys'])
    buildable = [k for k, v in cen['skeys'].items() if any(n in gen for n in v)]
    return dict(scenes=len(cen['names']), generated=len(gen), pipeline_keys=len(cen['pipes']), pass_program_keys=len(cen['passes']), pipeline_pass_pairs=len(cen['pairs']),
                scene_keys=nk, jointly_usable=len(buildable), cross_product=len(cen['pipes']) * len(cen['passes']))


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=INV)
    a = ap.parse_args(argv)
    cen = census()
    rows = run_experiments(progress=True)
    p1, p2, cls = write_tables(cen, rows, a.out)
    print(json.dumps(numbers(cen), indent=1))
    print(p1, p2)


if __name__ == '__main__':
    main()

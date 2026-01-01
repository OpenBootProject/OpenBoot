#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen audit of the hand-over sets already on disk (fix pass 1, D.1): every set of ./scratch/agxgen/{m2,m3a,m3b,m3c,m3d,m4} goes through the dangling-pointer check and the full comparison
with its proven counterpart WITHOUT rewriting a file.

    python3 -m tools.agxgen.audit --out inventory/sets-audit.tsv [--sets-all ./scratch/agxgen/m3d/sets-all.txt] [--names a,b]

For an M2 / M3 set: the scene is rebuilt with today's builder and the pool VA rule the set on disk was made with (the old "0x8000 after every allocation" rule, restored for this run only) and
the packed container must equal the file on disk byte for byte; then gensets.one compares it with the proven set (cmpset: byte classes, relocation sites with named classes, unmatched
segments, bytes inside ranges the proven set's own pointers reach).  A set whose file differs from that rebuild, or whose comparison did not run, is NOT COMPARED and held.  The file on disk is
checked for dangling pointers by its own relocation graph (reach.container_dangling).  M4 sets have no proven counterpart: dangling check, rebuilt-equals-disk and the footprint source of the
properties they combine (captured one-property pairs vs builder-derived footprints, m4/footprints.json).
"""
import argparse
import csv
import json
import os
import re
import sys

try:
    from . import blobstore, build as B, container as C, decode as DEC, gensets, layout as L, pack, reach as RCH, scenecache, scenedesc, scoreboard as SB
except ImportError:
    import blobstore, build as B, container as C, gensets, pack, reach as RCH, scenecache, scenedesc
    import decode as DEC
    import layout as L
    import scoreboard as SB

SETS_ROOT = './scratch/agxgen'
BATCHES = ('m2', 'm3a', 'm3b', 'm3c', 'm3d', 'm4')
M2_SOURCES = {'gen_t0_cc': 'r2_t0', 'gen_t0_vp': 'r2_t0', 'gen_t0_dev': 'r2_t0', 'gen_rtri_dev': 'r_tri', 'gen_t0_cc2': 'r2_t0'}
GEO = ('gen_geo10k', 'gen_geo100k', 'gen_geo1m')
MSAA = ('gen_ms4', 'gen_ms2', 'gen_ms8', 'gen_smask', 'gen_a2c', 'gen_ms4smask', 'gen_ms4sr', 'gen_ms4dep')
REVIEWER_ORDER = ('gen_rtri', 'gen_t0')
# M4 combinations whose footprint rests on a property without a captured pair are listed from m4/footprints.json at run time; vertex_data is ignored (every combination has it)
OLD_GAP = 0x8000


class old_va_rule(object):
    """context manager: the pool VA rule the sets on disk were made with (0x8000 after every allocation) instead of hardware fact"""
    def __enter__(self):
        self.saved = L.next_va
        L.next_va = lambda va, size: va + size + OLD_GAP
        return self

    def __exit__(self, *a):
        L.next_va = self.saved


def read_sets_all(path):
    rows = []
    for line in open(path):
        if line.startswith('#') or not line.strip():
            continue
        p = line.rstrip('\n').split('\t')
        rows.append(p[:3])
    return rows


def audit_m3(name, batch, store, idx):
    """dict of the audit columns for one M2 / M3 set"""
    disk = os.path.join(SETS_ROOT, batch, name + '.rpl')
    out = dict(name=name, batch=batch, scene='', donor_class='', policy='none: regime derived from creation_order', same_vas='no proven set', compared='NOT COMPARED', wrong='', omitted='', placement='',
               dangling='', hold=[], notes=[], sites='')
    cdisk = C.Container.read(disk, strict=False)
    blob = open(disk, 'rb').read()
    if name in idx:
        proven, scene, text = idx[name]
    else:
        proven, scene, text = None, M2_SOURCES.get(name), ''
    out['scene'] = scene or ''
    if proven is None or scene is None:
        d = RCH.container_dangling(cdisk)
        out['dangling'] = len(d)
        out['compared'] = 'NOT COMPARED (no proven counterpart: a variant of %s)' % (scene or '?')
        out['hold'] = (['dangling pointers %d' % len(d)] if d else [])
        ev0 = SB.evaluate(scene, store, indep=True) if scene else {}
        out['donor_class'] = {'yes': 'independent', 'self': 'own-capture', 'diff': 'independent-fails-a-check'}.get(ev0.get('indep'), 'own-capture') + ' (no proven set in the INDEX files)'
        return out
    ev = SB.evaluate(scene, store, indep=True)
    out['donor_class'] = {'yes': 'independent', 'self': 'own-capture', 'diff': 'independent-fails-a-check'}.get(ev.get('indep'), 'own-capture' if ev['status'] != 'GENERATED' else ev.get('indep'))
    out['placement'] = 'yes' if ev.get('placement') else ''
    with old_va_rule():
        row = gensets.one(scene, proven, text, store, '/nonexistent', write=False)
    pk = row.get('pk')
    if ev['status'] != 'GENERATED' and not (ev['status'] == 'DIFF' and ev['placement']):
        out['hold'].append('scene not generated today: %s' % (ev['reasons'] or list(ev['groups'])[:2]))
    if pk is None:
        out['compared'] = 'NOT COMPARED (%s)' % row['compared_why']
        out['hold'] += row['hold'] or ['not rebuilt']
        pdang = RCH.container_dangling(cdisk, C.Container.read(os.path.join(gensets.REPLAY[proven.split('_')[0]], proven + '.rpl'), strict=False)) if True else []
        out['dangling'] = len(pdang)
        return out
    same_disk = pk.container.to_bytes() == blob
    prov_c = C.Container.read(os.path.join(gensets.REPLAY[proven.split('_')[0]], proven + '.rpl'), strict=False)
    dd = RCH.container_dangling(cdisk, prov_c, RCH.runtime_ranges(row['pk'] and B.build(scenedesc.load(os.path.join(SB.SCENES, scene + '.json')), store)))
    out['dangling'] = len(dd) + len(row['dangling'])
    if dd:
        out['hold'].append('the file on disk has %d dangling pointers: %s' % (len(dd), '; '.join('%s+0x%x -> %s+0x%x' % (x.ptr.src_role or 'user', x.ptr.src_off, x.ptr.dst_role, x.ptr.dst_off) for x in dd[:3])))
    out['same_vas'] = 'yes' if [(s.gpu, s.size) for s in cdisk.segments] == [(s.gpu, s.size) for s in prov_c.segments] else 'no'
    if not same_disk:
        out['compared'] = 'NOT COMPARED (the file on disk differs from today\'s builder with the same VA rule)'
        have = {s.gpu for s in cdisk.segments}
        lost = [s for s in prov_c.segments if s.gpu not in have and s.kind != C.K_GAP and any(prov_c.seg_of(r.target) == prov_c.segments.index(s) for r in prov_c.relocs)]
        if lost:
            out['hold'].append('the file on disk does not map %s that pointers of the proven set name (the rebuilt set does)' % ', '.join('0x%x (0x%x bytes)' % (s.gpu, s.size) for s in lost))
        out['hold'].append(out['compared'])
        return out
    out['compared'] = row['compared'] if row['compared'] == 'yes' else 'NOT COMPARED (%s)' % row['compared_why']
    out['wrong'] = 'NOT COMPARED' if row['wrong'] is None else row['wrong']
    out['omitted'] = 'NOT COMPARED' if row['omitted'] is None else row['omitted']
    out['sites'] = json.dumps(row['site_class_counts'], sort_keys=True)
    out['hold'] += row['hold']
    out['unmatched_proven'] = len(row['unmatched_proven'])
    out['notes'] = row['note'][:1]
    return out


def m4_sources():
    here = os.path.dirname(os.path.abspath(__file__))
    fp = json.load(open(os.path.join(here, 'm4', 'footprints.json')))
    return {k: v['source'] for k, v in fp.items()}


def _capture_dangling_targets(scene_name, store):
    s = scenecache.load(os.path.join(scenecache.ROOTS['3'], scene_name))
    cp = DEC.decode_pass(s, canonical=True)
    am = L.canon_addr_map(s, cp.rolemap)
    d = scenedesc.load(os.path.join(SB.SCENES, scene_name + '.json'))
    built = B.build(d, store)
    csp, cptrs, cscan = RCH.capture_space(s, cp.rolemap, am, DEC.encode_pass(cp, am), SB.variant_prefix(store, scene_name), RCH.buffer_cuts(built))
    return {(x.ptr.dst_role, x.ptr.dst_off) for x in RCH.closure(csp, cptrs, cscan).dangling}


def audit_m4(name, store):
    """M4 combination set: dangling check of the container on disk, rebuilt-equals-disk, footprint sources of its properties"""
    import importlib
    try:
        from .m4 import checks, make
    except ImportError:
        from m4 import checks, make
    cname = name[len('gen_c_'):]
    out = dict(name=name, batch='m4', scene=cname, donor_class='', policy='none: regime derived from creation_order', same_vas='no proven set', compared='NOT COMPARED (new combination: no proven set)', wrong='', omitted='',
               placement='', dangling='', hold=[], notes=[], sites='')
    disk = os.path.join(SETS_ROOT, 'm4', name + '.rpl')
    blob = open(disk, 'rb').read()
    cdisk = C.Container.read(disk, strict=False)
    with old_va_rule():                                        # the pool VA rule the file on disk was made with
        d, built = checks.build_combo(cname)
        pk = pack.make_container(built, name)
    c = make.COMBOS[cname]
    out['donor_class'] = 'own-capture' if built.donor in (c.base, c.nearest) else 'independent'
    dd = RCH.container_dangling(cdisk, None, RCH.runtime_ranges(built))
    shared = _capture_dangling_targets(c.nearest or c.base, store)          # a pointer into the unused tail of a heap that the nearest capture has too (r_indirect_idx: CONST+0x8210) is not a defect
    dd = [x for x in dd if (x.ptr.dst_role, x.ptr.dst_off) not in shared]
    out['dangling'] = len(dd)
    if dd:
        out['hold'].append('dangling pointers %d' % len(dd))
    if pk.container.to_bytes() != blob:
        out['hold'].append('the file on disk differs from today\'s builder')
    row = json.load(open(os.path.join(SETS_ROOT, 'm4', 'summary.json'))).get(cname, {})
    props = [p for p in (row.get('check_a') or {}).get('props', []) if p != 'vertex_data']
    src = m4_sources()
    derived = [p for p in props if src.get(p, '').startswith('builder-derived')]
    out['notes'] = ['footprint: %s' % ('builder-derived for ' + ', '.join(derived) if derived else 'captured one-property pairs only'), 'properties: ' + ', '.join(props), 'nearest %s' % c.nearest or c.base]
    out['m4_footprint'] = 'builder-derived' if derived else 'captured pairs only'
    out['nearest_scene'] = c.nearest or c.base
    return out


def run(names=None, sets_all=None):
    store = blobstore.Store().load()
    idx = {n: (p, sc, t) for p, sc, t in gensets.proven_index() for n in [gensets.gen_name(p)]}
    rows = read_sets_all(sets_all or os.path.join(SETS_ROOT, 'm3d', 'sets-all.txt'))
    out = []
    for name, id_, batch in rows:
        if names and name not in names:
            continue
        try:
            r = audit_m4(name, store) if batch == 'm4' else audit_m3(name, batch, store, idx)
        except Exception as e:
            r = dict(name=name, batch=batch, scene='', donor_class='', policy='', same_vas='', compared='NOT COMPARED (error %s)' % type(e).__name__, wrong='', omitted='', placement='', dangling='', hold=['audit error %s: %s' % (type(e).__name__, str(e)[:100])], notes=[], sites='')
        r['id'] = id_
        out.append(r)
        sys.stderr.write('%-40s %-4s %s\n' % (r['name'], r['batch'], r['hold'] or 'ok'))
    return out


def verdict(r):
    h = list(r['hold'])
    if r['name'] in GEO:
        h.append('proven counterpart fails on hardware (gpudb #1765, gate 21): run only next to a fresh proven run')
    return 'hold: ' + '; '.join(h) if h else 'ok'


def order(rows):
    """the recommended run order (m3-review.md): 1 gen_rtri, gen_t0; 2 independent donor at the proven VAs; 3 own capture at the proven VAs; 4 other VAs; 5 MSAA family; 6 placement-only; 7 gen_geo*;
    held sets last (no number); the M4 sets follow the set of their nearest scene"""
    m3 = [r for r in rows if r['batch'] != 'm4']
    ok = [r for r in m3 if verdict(r) == 'ok' or r['name'] in GEO]

    def grp(r):
        if r['name'] in REVIEWER_ORDER:
            return 1
        if r['name'] in GEO:
            return 7
        if r['placement']:
            return 6
        if r['name'] in MSAA:
            return 5
        if r['same_vas'] == 'no':
            return 4
        if r['donor_class'] == 'independent':
            return 2
        return 3
    ok.sort(key=lambda r: (grp(r), REVIEWER_ORDER.index(r['name']) if r['name'] in REVIEWER_ORDER else 0, int(r['id'])))
    seq = [r['name'] for r in ok]
    set_of = {r['scene']: r['name'] for r in m3 if r['scene']}
    m4 = [r for r in rows if r['batch'] == 'm4' and verdict(r) == 'ok']
    tail = []
    for r in sorted(m4, key=lambda r: (r.get('m4_footprint') != 'captured pairs only', int(r['id']))):
        anchor = set_of.get(r.get('nearest_scene'))
        if anchor in seq:
            i = seq.index(anchor) + 1
            while i < len(seq) and seq[i].startswith('gen_c_'):
                i += 1
            seq.insert(i, r['name'])
        else:
            tail.append(r['name'])
    seq += tail
    return {n: i + 1 for i, n in enumerate(seq)}, {r['name']: grp(r) for r in ok}


def write(out, path, sets_all_path):
    rank, groups = order(out)
    cols = ['name', 'batch', 'source_scene', 'donor_class', 'policy_dependence', 'same_pool_vas_as_proven', 'compared', 'wrong', 'omitted', 'placement', 'dangling_pointers', 'relocation_site_classes', 'm4_footprint', 'run_order', 'verdict', 'notes']
    with open(path, 'w') as f:
        f.write('\t'.join(cols) + '\n')
        for r in out:
            f.write('\t'.join(str(x) for x in (r['name'], r['batch'], r['scene'], r['donor_class'], r['policy'], r['same_vas'], r['compared'], r['wrong'], r['omitted'], r['placement'], r['dangling'], r['sites'],
                                              r.get('m4_footprint', ''), rank.get(r['name'], ''), verdict(r), ' | '.join(r['notes']))) + '\n')
    return rank


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--sets-all')
    ap.add_argument('--names')
    a = ap.parse_args(argv)
    out = run(set(a.names.split(',')) if a.names else None, a.sets_all)
    rank = write(out, a.out, a.sets_all)
    import collections
    c = collections.Counter('ok' if verdict(r) == 'ok' else 'hold' for r in out)
    print(dict(c))
    for r in out:
        if verdict(r) != 'ok':
            print('  %-40s %s' % (r['name'], verdict(r)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

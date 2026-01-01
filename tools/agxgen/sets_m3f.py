#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen M3f hand-over sets: the existing counterpart sets rebuilt with today's builder as NEW files with the suffix `_r2` (nothing in m2 .. m4 / fix1 is overwritten or deleted).

    python3 -m tools.agxgen.sets_m3f --out ./scratch/agxgen/m3f [--scratch DIR] [--names a,b] [--no-patch]

Per counterpart set (a gen_<x> of a hardware-proven g12_* / b2_* / b3_* set, from the batch directories m2 m3a m3b m3c m3d m3e fix1):
  * the scene is rebuilt (gensets.one: the same builder, the pool VA rule of hardware fact, the full comparison with the proven container: wrong / omitted / dangling / site classes);
  * the container is compared with the file on disk (segments, bytes, relocation records; the listing text is ignored): equal -> UNCHANGED, no `_r2` file; different -> `<name>_r2` is written
    (.rpl .crc .exp .txt) when the full comparison is clean, and the row says whether its pool VAs (segment VA and size list) equal the proven set's, which the file on disk did or did not;
  * class independent / own: the scoreboard's independent run of the scene (own capture = no other scene has the item keys);
  * a set whose comparison did not run is NOT COMPARED, a set with a dangling pointer is not written (gensets.one).
Also writes handover.md and sets.patch (S1 rows on top of the patches of m3d, fix1 and m3e: ids from 281).
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

try:
    from . import blobstore, container as C, gensets, scoreboard as SB
except ImportError:
    import blobstore, gensets
    import container as C
    import scoreboard as SB

ROOT = './scratch/agxgen'
BATCHES = ('m2', 'm3a', 'm3b', 'm3c', 'm3d', 'm3e', 'fix1')
BASE_REPO_REV = 'f6e1ac98'
PATCHES = ('m3d/sets-all.patch', 'fix1/sets.patch', 'm3e/sets.patch')
GEO = ('gen_geo10k', 'gen_geo100k', 'gen_geo1m')              # their proven counterparts fail on hardware: hold, not rebuilt


def existing_sets():
    """{set name: file path of its .rpl} for every set of the batch directories (the live copy, else held/)"""
    out = {}
    for b in BATCHES:
        for f in sorted(glob.glob(os.path.join(ROOT, b, 'gen_*.rpl'))):
            out.setdefault(os.path.basename(f)[:-4], (b, f))
    for b in BATCHES:
        for f in sorted(glob.glob(os.path.join(ROOT, b, 'held', 'gen_*.rpl'))):
            out.setdefault(os.path.basename(f)[:-4], (b + '/held', f))
    return out


def counterparts():
    """[(set name, scene, proven set, proven description)] in INDEX order, one row per gen name"""
    seen, out = set(), []
    for proven, scene, text in gensets.proven_index():
        nm = gensets.gen_name(proven)
        if nm in seen:
            continue
        seen.add(nm)
        out.append((nm, scene, proven, text))
    return out


def container_equal(a, b):
    """(equal, why): two replay containers hold the same segments (VA, size, bytes), the same relocation records and the same record / user block; the listing text is not compared"""
    try:
        from . import cmpset
    except ImportError:
        import cmpset
    ca, cb = C.Container.read(a, strict=False), C.Container.read(b, strict=False)
    if [(s.gpu, s.size) for s in ca.segments] != [(s.gpu, s.size) for s in cb.segments]:
        return False, 'segment VAs / sizes differ'
    for x, y in zip(ca.segments, cb.segments):
        if cmpset._full(x) != cmpset._full(y):
            return False, 'segment 0x%x bytes differ' % x.gpu
    if ca.rec != cb.rec:
        return False, 'user block / record differs'
    key = lambda c: sorted((r.seg, r.off, r.kind, r.target, r.pad) for r in c.relocs)
    if key(ca) != key(cb):
        return False, 'relocation records differ'
    return True, ''


def vas_of(path):
    c = C.Container.read(path, strict=False)
    return [(s.gpu, s.size) for s in c.segments]


def va_relation(gen, proven):
    """'yes' when the segment lists (VA, size) are equal, 'subset' when every generated segment is a proven segment (the proven set maps further zero-fill pools no pointer names), else 'no'"""
    if gen == proven:
        return 'yes'
    return 'subset' if set(gen) <= set(proven) else 'no'


def indep_class(scene, cache):
    if scene not in cache:
        cache[scene] = SB.evaluate(scene, cache['store'])
    r = cache[scene]
    return {'yes': 'independent', 'self': 'own capture', 'diff': 'own capture (independent run fails a check)'}.get(r.get('indep'), 'own capture') if r['status'] == 'GENERATED' else r['status']


def rebuild(names=None, scratch=None, out=None, log=sys.stderr):
    """[dict] one row per counterpart set that exists on disk"""
    store = blobstore.Store().load()
    ex = existing_sets()
    cache = {'store': store}
    rows = []
    scratch = scratch or tempfile.mkdtemp(prefix='m3f-sets-')
    os.makedirs(scratch, exist_ok=True)
    for nm, scene, proven, text in counterparts():
        if names and nm not in names:
            continue
        if nm not in ex or nm in GEO or nm.endswith('_r2'):
            continue
        batch, path = ex[nm]
        suffix = '_r2'
        if os.path.exists(os.path.join(ROOT, 'fix1', nm + '_r2.rpl')):          # gen_2draw / gen_fbclossy: fix pass 1 already wrote <name>_r2 (the replacement of the faulty file): compare with that one, a new file would be _r3
            batch, path = 'fix1', os.path.join(ROOT, 'fix1', nm + '_r2.rpl')
            suffix = '_r3'
        row = dict(name=nm, new=nm + suffix, scene=scene, proven=proven, desc=text, batch=batch, path=path, status='', klass='', unchanged=None, why='', same_vas_new=None, same_vas_old=None, gen=None, files=[])
        try:
            g = gensets.one(scene, proven, text, store, scratch, write=True, name=nm + suffix)
        except Exception as e:
            row.update(status='ERROR', why='%s: %s' % (type(e).__name__, str(e)[:160]))
            rows.append(row)
            continue
        row['gen'] = g
        row['status'] = g['status']
        row['klass'] = indep_class(scene, cache)
        prov_dir = gensets.REPLAY[proven.split('_')[0]]
        pv_vas = vas_of(os.path.join(prov_dir, proven + '.rpl'))
        row['same_vas_old'] = va_relation(vas_of(path), pv_vas)
        row['same_vas_new'] = va_relation([(x.gpu, x.size) for x in g['pk'].container.segments], pv_vas) if g.get('pk') is not None else 'no'
        new_rpl = os.path.join(scratch, nm + suffix + '.rpl')
        if g['files'] and os.path.exists(new_rpl) and not g['hold']:
            eq, why = container_equal(new_rpl, path)
            row['unchanged'], row['why'] = eq, why
            if eq:
                for f in g['files']:
                    if os.path.exists(f):
                        os.remove(f)
                row['files'] = []
            else:
                row['files'] = list(g['files'])
        else:
            row['why'] = '; '.join(g['hold']) or g['compared_why'] or ''.join(g['note'])[:200]
            row['files'] = [f for f in g['files'] if os.path.exists(f)]
        rows.append(row)
        log.write('%-18s %-22s %-12s same_vas old/new %s/%s %s wrong=%s omitted=%s %s\n' % (nm, scene, row['status'], row['same_vas_old'], row['same_vas_new'], 'UNCHANGED' if row['unchanged'] else 'NEW', g['wrong'], g['omitted'], g['hold']))
        log.flush()
    return rows, scratch


def reconstruct_trunk_file(dest):
    """openboot/src/agx_rplfile.c of trunk f6e1ac98 with the patches of m3d (sets-all), fix1 and m3e applied: the file the new rows go onto"""
    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
    txt = subprocess.run(['git', '-C', repo, 'show', '%s:openboot/src/agx_rplfile.c' % BASE_REPO_REV], capture_output=True, check=True).stdout
    d = os.path.dirname(dest)
    os.makedirs(d, exist_ok=True)
    os.makedirs(os.path.join(d, 'openboot', 'src'), exist_ok=True)
    f = os.path.join(d, 'openboot', 'src', 'agx_rplfile.c')
    with open(f, 'wb') as fh:
        fh.write(txt)
    for p in PATCHES:
        subprocess.run(['patch', '-p1', '-d', d, '-i', os.path.join(ROOT, p)], capture_output=True, check=True)
    return f


def make_patch(names, scratch):
    """unified diff adding S1 rows for `names` after the last row of the file with the m3d / fix1 / m3e patches applied; verified with patch --dry-run on a fresh copy"""
    work = os.path.join(scratch, 'patchwork')
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    f = reconstruct_trunk_file(os.path.join(work, 'x'))
    text = open(f).read()
    m = re.search(r'(    S1\("[^"]+"\))\);\n#undef S1', text)
    lines = text.split('\n')
    last = [i for i, l in enumerate(lines) if re.match(r'\s+S1\("[^"]+"\);\s*$', l)]
    if len(last) != 1:
        raise SystemExit('cannot find the last S1 row')
    i = last[0]
    new = list(lines)
    new[i] = new[i].rstrip(';')
    for k, nm in enumerate(names):
        new.insert(i + 1 + k, '    S1("%s")%s' % (nm, ';' if k == len(names) - 1 else ''))
    a = os.path.join(work, 'a.c')
    b = os.path.join(work, 'b.c')
    open(a, 'w').write(text)
    open(b, 'w').write('\n'.join(new))
    r = subprocess.run(['diff', '-u', '--label', 'a/openboot/src/agx_rplfile.c', '--label', 'b/openboot/src/agx_rplfile.c', a, b], capture_output=True, text=True)
    patch = r.stdout.replace('--- a/openboot/src/agx_rplfile.c', '--- a/openboot/src/agx_rplfile.c').replace('+++ b/openboot/src/agx_rplfile.c', '+++ b/openboot/src/agx_rplfile.c')
    # dry run on a fresh copy
    chk = os.path.join(work, 'chk')
    os.makedirs(os.path.join(chk, 'openboot', 'src'))
    shutil.copy(f, os.path.join(chk, 'openboot', 'src', 'agx_rplfile.c'))
    pf = os.path.join(work, 'x.patch')
    open(pf, 'w').write(patch)
    dr = subprocess.run(['patch', '--dry-run', '-p1', '-d', chk, '-i', pf], capture_output=True, text=True)
    if dr.returncode != 0:
        raise SystemExit('patch --dry-run failed: %s' % dr.stdout + dr.stderr)
    return patch, text.count('S1("')


def handover(rows, first_id, nset_before):
    L = ['# agxgen M3f hand-over: the existing counterpart sets rebuilt with today\'s builder (suffix _r2); ids at trunk f6e1ac98 + m3d/sets-all.patch + fix1/sets.patch + m3e/sets.patch start at %d; identify by NAME' % first_id, '',
         'Nothing in ./scratch/agxgen/{m2,m3a,m3b,m3c,m3d,m3e,fix1,sz,m4} was touched.  A set is written as `<name>_r2` only when its container differs from the file on disk AND the full comparison with the proven set is clean (wrong 0, omitted 0, no dangling pointer, no unexplained relocation site).',
         'Columns: class = independent donor (the scene\'s items also come from another scene: scoreboard `indep yes`) or own capture (no other scene has the item keys); same VAs = the container\'s segment list (VA and size) equals the proven set\'s; compared = cmpset full comparison against the hardware-proven container.', '',
         '| id | new file | replaces | class | same VAs as proven (old file / new) | compared | wrong / omitted | run order | note |', '|---|---|---|---|---|---|---|---|---|']
    i = first_id
    order = sorted([r for r in rows if r['files'] and not r['gen']['hold']], key=lambda r: (r['same_vas_new'] == 'no', r['same_vas_new'] == 'subset', r['klass'] != 'independent', r['name']))
    for k, r in enumerate(order, 1):
        g = r['gen']
        r['id'], r['order'] = None, k
    # ids follow the order of the S1 rows = the order of the table (sorted by run order)
    for r in order:
        r['id'] = i
        g = r['gen']
        note = []
        if r['placement'] if 'placement' in r else g.get('placement'):
            note.append('placement only: pass-program code records at the context donor\'s heap offsets')
        if g['classes'].get('unreached'):
            note.append('differing bytes only in class unreached (%d)' % g['classes']['unreached'])
        L.append('| %d | %s | %s (%s) | %s | %s / %s | %s | %s / %s | %d | %s |' % (i, r['new'], r['name'], r['batch'], r['klass'], r['same_vas_old'], r['same_vas_new'],
                                                                                  'yes' if g['compared'] == 'yes' else 'NOT COMPARED', g['wrong'], g['omitted'], r['order'], '; '.join(note) or '-'))
        i += 1
    rest = [r for r in rows if r not in order]
    L += ['', '## Not rewritten', '', '| set | scene | result | why |', '|---|---|---|---|']
    for r in rest:
        res = 'UNCHANGED (container equal to the file on disk)' if r['unchanged'] else (r['status'] or 'ERROR')
        L.append('| %s (%s) | %s | %s | %s |' % (r['name'], r['batch'], r['scene'], res, ('same VAs as proven: %s' % r['same_vas_new']) if r['unchanged'] else r['why']))
    return '\n'.join(L) + '\n'


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--scratch')
    ap.add_argument('--names')
    ap.add_argument('--no-patch', action='store_true')
    a = ap.parse_args(argv)
    os.makedirs(a.out, exist_ok=True)
    rows, scratch = rebuild(set(a.names.split(',')) if a.names else None, a.scratch or a.out + '.scratch')
    kept = [r for r in rows if r['files']]
    for r in kept:
        dest = os.path.join(a.out, 'held') if r['gen']['hold'] else a.out         # a set with a hold reason is never in the hand-over
        os.makedirs(dest, exist_ok=True)
        for f in r['files']:
            if os.path.exists(f):
                shutil.copy(f, os.path.join(dest, os.path.basename(f)))
    names = [r['new'] for r in sorted([r for r in kept if not r['gen']['hold']], key=lambda r: (r['same_vas_new'] == 'no', r['same_vas_new'] == 'subset', r['klass'] != 'independent', r['name']))]
    if not a.no_patch and names:
        patch, nbefore = make_patch(names, scratch)
        with open(os.path.join(a.out, 'sets.patch'), 'w') as f:
            f.write('# sets.patch (M3f): S1 rows of the _r2 sets, ids from 281 (after m3d/sets-all.patch, fix1/sets.patch and m3e/sets.patch; %d S1 rows before); apply AFTER them; identify the sets by NAME\n' % nbefore)
            f.write(patch)
    with open(os.path.join(a.out, 'handover.md'), 'w') as f:
        f.write(handover([r for r in rows if not r['gen'] or not r['gen']['hold']] + [r for r in rows if r['gen'] and r['gen']['hold']], 281, 0))
    n_new = len(kept)
    print('%d counterpart sets considered, %d written as _r2, %d unchanged' % (len(rows), n_new, sum(1 for r in rows if r['unchanged'])))
    return 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen scoreboard (M3): for every scene of corpus 3, what `build_pass(description)` does against the capture.

    python3 -m tools.agxgen.scoreboard [--out inventory/m3-scoreboard.tsv] [--scenes a,b] [--summary]

Status per scene
  GENERATED    built; the leaf diff against the canonical capture decode is empty, zero overrides, every typed role packs to the captured bytes at the capture's address map (only
               "unreached" device content may be missing), and the shifted-address round trip decodes to the same pass
  DIFF         built, but one of these fails (a pure heap-placement difference is a DIFF whose only group is "placement:..."; those are counted apart in the summary); the differing fields are listed grouped by object.field ("bytes:..." / "shifted:..." for the two byte level checks)
  UNSUPPORTED  the builder raised NotSupported (it refuses what it does not handle: the reason text and the stable feature keys are listed)
  ERROR        any other exception: a bug
Column `indep`: GENERATED also with the scene's own blob-store items withheld (another scene of the same key is the donor), "self" = no other scene has the key.
"""
import argparse
import collections
import copy
import glob
import os
import re
import sys

try:
    from . import blobstore, build as B, bytecov, decode as DEC, progprops, reach as RCH, scenecache, scenedesc, shifted as SH
except ImportError:
    import blobstore, build as B, bytecov, progprops, scenecache, scenedesc
    import reach as RCH
    import decode as DEC
    import shifted as SH

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(HERE, 'scenes')
INDEX_GLOBS = ('./scratch/agxcap-m5-2026-11-20/replay12/INDEX.txt', './scratch/agxcap-m5-2026-11-20/replay13/INDEX.txt', './scratch/agxcap-m5-2026-11-21/replay14/INDEX.txt')
SNAPSHOT = os.path.join(HERE, 'tests', 'data', 'm3_generated.txt')
SNAP_PIN = {}


def scene_names():
    return sorted(os.path.basename(f)[:-5] for f in glob.glob(os.path.join(SCENES, '*.json')))


def proven_sets():
    """{scene: [set name]} from the INDEX.txt of the hardware-proven sets (g12_*, b2_*, b3_*); the scene is the first word in parentheses"""
    out = collections.defaultdict(list)
    for p in INDEX_GLOBS:
        if not os.path.exists(p):
            continue
        for line in open(p):
            m = re.match(r'id (\d+) (\S+) \((\S+?)[,)]', line)
            if m:
                out[m.group(3)].append(m.group(2))
    return dict(out)


def policy_of(d):
    """the layout regime of a scene, derived from the description (creation_order); nothing is read from the capture program"""
    return blobstore.buffer_regime(scenedesc.to_dict(d))


def group_of(path, dotted):
    """object.field grouping of a leaf difference: the stream index and the array index are dropped"""
    obj = re.sub(r'\[\d+\]', '[]', path)
    obj = re.sub(r'^obj:', '', obj)
    fld = re.sub(r'\[\d+\]', '[]', dotted)
    return '%s.%s' % (obj, fld)


def variant_prefix(store, name):
    """{role: length} of the device prefix of the capture's own bundle when it is not the standard one (blobstore: r3_rt_frag)"""
    vp = store.scenes[name]['unreached'].get('variant_prefix') if name in store.scenes else None
    return {{'USC': 'USC_HEAP', 'ETAB': 'ETAB'}[k]: v for k, v in (vp or {}).items()}


def typed_roles_clean(built, scene, rolemap, cap_pass=None, prefix=None, with_cov=None):
    """[] when every role reproduced == nonzero except device runs OUTSIDE every range the capture's own pointers reach ('unreached', reach.py), nothing extra, and no new dangling pointer; else the problems"""
    cov = bytecov.coverage(built, scene, rolemap, cap_pass=cap_pass, prefix=prefix)
    if with_cov is not None:
        with_cov.append(cov)
    bad = []
    for role, r in cov.roles.items():
        for o, n, c in r['runs']:
            if c != 'unreached':
                bad.append('bytes:%s %s +0x%x len %d' % (role, c, o, n))
        for o, n in r['extra']:
            bad.append('bytes:%s EXTRA +0x%x len %d' % (role, o, n))
    for d in cov.dangling:
        bad.append('dangling:%s+0x%x -> %s+0x%x (%s)' % (d.ptr.src_role or 'command', d.ptr.src_off, d.ptr.dst_role, d.ptr.dst_off, d.why[:50]))
    return bad


def moved_records_present(cov, built):
    """placement scenes: every USC record the capture's pointers reach (beyond the prefix) is in the built USC heap, byte for byte, at some written offset (the pointers to it were compared as items)"""
    pi = cov.packed_pool
    pool = bytes(pi.pools.get('USC_HEAP', b''))
    sp = cov.cap_space.mem['USC_HEAP']
    bad = []
    for lo, hi in cov.cap_reach.ranges.get('USC_HEAP', ()):
        if hi <= 0x26c0:
            continue
        for st, sz in RCH.records(sp[lo:hi]):
            rec = sp[lo + st:lo + st + sz]
            if rec not in pool:
                bad.append('bytes:USC_HEAP record +0x%x len %d missing from the built heap' % (lo + st, sz))
    return bad


def _resolve(bun, role, offset):
    """(item kind / tag, offset inside the item) of a pointer into a role of a store bundle, or None"""
    for it in bun.items.values():
        if it.role == role and it.offset <= offset < it.offset + it.length:
            return (it.kind, it.tag, offset - it.offset)
    return None


def placement_same_items(built, cap, name, store, moved=None):
    """True when the blobs of `built` and `cap` differ only in USC-heap pointers that resolve to the same item (store kind / tag) at the same offset inside it, the item of the built pass being
    taken from the donor's bundle and the item of the capture from the scene's own bundle.  Compares addresses as (item, offset) instead of raw heap offsets."""
    if name not in store.scenes or built.donor not in store.scenes:
        return False
    bd, bc = (built.bundle or store.bundle(built.donor)), store.bundle(name)
    cb = {x.how: x for x in cap.blobs}
    for x in built.pass_.blobs:
        y = cb.get(x.how)
        if y is None:
            return False
        new = []
        for sa, sb in zip(x.sites, y.sites):
            if (sa.offset, sa.form) != (sb.offset, sb.form):
                return False
            ta = sa.sym if sa.sym is not None else sa.va
            tb = sb.sym if sb.sym is not None else sb.va
            if ta != tb:
                if sa.sym is None or sb.sym is None or sa.sym.role != 'USC_HEAP' or sb.sym.role != 'USC_HEAP':
                    return False
                ra, rb = _resolve(bd, 'USC', sa.sym.offset), _resolve(bc, 'USC', sb.sym.offset)
                if ra is None or ra != rb:
                    return False
                sa = sb
                if moved is not None:
                    moved.append((x.role, x.offset + sb.offset))
            new.append(sa)
        if len(x.sites) != len(y.sites):
            return False
        x2 = copy.copy(x)
        x2.sites = new
        if DEC.normalized_blob_sha(x2) != DEC.normalized_blob_sha(y):
            return False
    return True


def _in_moved(p, moved):
    m = re.match(r'bytes:(\w+) \w+ \+0x([0-9a-f]+) len (\d+)', p)
    if not m:
        return False
    role, o, n = m.group(1), int(m.group(2), 16), int(m.group(3))
    return any(r == role and o >= a and o + n <= a + 8 for r, a in moved)


def usc_items_same(built, name, store):
    """the USC-heap items (store identity: payload hash with holes zeroed) of the donor are the items of the scene's own bundle, in the same order"""
    bd, bc = (built.bundle or store.bundle(built.donor)), store.bundle(name)
    key = lambda b: [it.name for it in sorted((i for i in b.items.values() if i.role == 'USC'), key=lambda i: i.offset)]
    return key(bd) == key(bc)


def _checks(name, store, built, cap, s, res):
    """every check of GENERATED on a built pass against the capture: leaf diff, blobs / objects, the placement rule, byte level (device bytes outside every reached range of the capture may be missing,
    nothing else; no new dangling pointer) and the shifted round trip.  Fills res['groups'] / res['placement'] / res['moved']; returns the number of problems"""
    groups = collections.Counter()
    placement, moved = False, []
    diffs = B.leaf_diff(built.pass_, cap)
    for path, dotted, a, b in diffs:
        groups[group_of(path, dotted)] += 1
    extra = DEC.diff_pass(built.pass_, cap, normalize_blobs=True, ignore=())
    if extra and not diffs and all(e.field in ('sha256', 'sites') and e.path.startswith('blob.user.') for e in extra):
        # the pointers into the USC heap are compared as (item, offset within the item): when every one resolves to the same item at the same offset inside it, the heap offset of the item itself
        # is only a placement choice (macOS and the donor differ by the size of earlier records): GENERATED, with the column `placement` = differs from macOS
        if placement_same_items(built, cap, name, store, moved):
            placement = True
            extra = []
        else:
            groups['placement:USC-heap pointers resolve to other items / other offsets inside an item'] += len(extra)
            extra = []
    elif extra and not diffs:
        groups['blobs/objects.' + str(extra[0])[:60]] += len(extra)
    if not diffs and not extra:
        covs = []
        for p in typed_roles_clean(built, s, cap.rolemap, cap, variant_prefix(store, name), covs):
            if placement and (p.startswith('bytes:USC_HEAP') or _in_moved(p, moved)):
                continue                 # the heap items sit at other offsets: compared as items below; the pointer bytes of a moved site are the placement itself
            groups[_byte_group(p)] += 1
        if placement and covs:
            for p in moved_records_present(covs[0], built):
                groups[_byte_group(p)] += 1
        if placement and not usc_items_same(built, name, store):
            groups['placement:USC-heap items differ from the capture\'s'] += 1
        img, p2, amap = SH.built_roundtrip(built)
        if DEC.diff_pass(SH.masked(built.pass_), SH.masked(p2), ignore=()):
            groups['shifted:round trip differs'] += 1
    if built.overrides_applied:
        groups['overrides'] += len(built.overrides_applied)
    res['groups'], res['placement'], res['moved'] = groups, placement, moved
    return sum(groups.values())


def _byte_group(p):
    """'bytes:ROLE class +0x.. len n' -> 'bytes:ROLE class' (one group per role and class, the runs are many); dangling pointers keep their text"""
    m = re.match(r'(bytes:\w+ \w+)( \+0x[0-9a-f]+ len \d+)?$', p)
    return m.group(1) if m else p


def evaluate(name, store, indep=True, join=None, exclude=()):
    """dict(scene, status, n, groups Counter, reasons [str], features [str], donor, indep, indep_groups, note).
    indep: the whole check again with the scene's own blob-store items withheld (another scene of the same key is the donor) AND the scene's own votes withheld from the program-property table
    (blobs/props.json): 'yes' = every check passes, 'diff' = built but a check fails (indep_groups), 'self' = no other scene has the key / the property key"""
    res = dict(scene=name, regime='', placement=False, status=None, n=0, groups=collections.Counter(), reasons=[], features=[], donor='', indep='', indep_groups={}, note='')
    d = scenedesc.load(os.path.join(SCENES, name + '.json'))
    try:
        s = scenecache.load(os.path.join(scenecache.ROOTS['3'], name))
    except Exception as e:
        s = None
        cap = None
        ctx = None
        res['note'] = 'no capture (%s)' % str(e)[:60]
    if s is not None:
        cap = DEC.decode_pass(s, canonical=True)
        ctx = B.ctx_of(cap)
    res['regime'] = policy_of(d)
    try:
        built = B.build(d, store, ctx=ctx, join=join, exclude=exclude)
    except B.NotSupported as e:
        res['status'] = 'UNSUPPORTED'
        res['reasons'] = [e.reason]
        res['features'] = list(e.features)
        return res
    except Exception as e:
        res['status'] = 'ERROR'
        res['reasons'] = ['%s: %s' % (type(e).__name__, str(e)[:120])]
        return res
    res['donor'] = built.donor
    res['composition'] = built.composition.text() if built.composition is not None else ''
    res['fields'] = built.field_classes()
    res['carried'] = dict(built.carried_counts())
    res['lookups'] = built.lookup_counts()
    if cap is None:
        res['status'] = 'DIFF'
        res['reasons'] = ['no capture to compare with']
        return res
    try:
        res['n'] = _checks(name, store, built, cap, s, res)
    except Exception as e:
        res['status'] = 'ERROR'
        res['reasons'] = ['check %s: %s' % (type(e).__name__, str(e)[:120])]
        return res
    res['status'] = 'DIFF' if res['n'] else 'GENERATED'
    if res['status'] == 'GENERATED' and indep:
        try:
            b2 = B.build(d, store, ctx=ctx, exclude=(name,), props=progprops.Props().without(name))
            r2 = dict(groups=None)
            n2 = _checks(name, store, b2, cap, s, r2)
            res['indep'] = 'yes' if not n2 else 'diff'
            res['indep_groups'] = dict(r2['groups'])
            res['indep_donor'] = b2.donor
        except B.NotSupported:
            res['indep'] = 'self'
        except progprops.NeedsProp as e:
            res['indep'] = 'self'
            res['indep_groups'] = {'only this scene voted for a program property: %s' % str(e)[:80]: 1}
        except Exception as e:
            res['indep'] = 'error'
            res['indep_groups'] = {'%s: %s' % (type(e).__name__, str(e)[:100]): 1}
    return res


def run(names=None, store=None, progress=False):
    store = store or blobstore.Store().load()
    out = []
    for i, n in enumerate(names or scene_names()):
        out.append(evaluate(n, store))
        if progress:
            sys.stderr.write('%3d %-28s %s\n' % (i, n, out[-1]['status']))
    scenecache.close_all()
    return out


def top_reasons(r, k=4):
    if r['status'] == 'UNSUPPORTED':
        return ' | '.join(r['features'])
    if r['status'] in ('DIFF',):
        return ' | '.join('%s x%d' % kv for kv in r['groups'].most_common(k)) or '; '.join(r['reasons'])
    return '; '.join(r['reasons'])


def write_tsv(results, path):
    sets = proven_sets()
    with open(path, 'w') as f:
        f.write('scene\tstatus\tn_diff_fields\ttop_reasons\tindep_donor\tproven_sets\tplacement_differs_from_macos\tlayout_regime\tpolicy_from_capture_program\tfields_by_rule\tfields_by_lookup\tfields_by_layout\tfields_carried_with_a_program\tfields_context\tindep_groups\n')
        for r in results:
            f.write('%s\t%s\t%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' % (r['scene'], r['status'], r['n'], top_reasons(r), r['indep'], ','.join(sets.get(r['scene'], [])), 'yes' if r.get('placement') else '', r.get('regime', ''), 'no', *[r.get('fields', {}).get(k, '') for k in ('rule', 'lookup', 'layout', 'carried', 'context')], ' | '.join(sorted(r.get('indep_groups', {}))[:3])))


def summary(results):
    """text: counts by status, by family, blockers ranked by number of scenes (a feature counts for every scene that lists it; 'sole' = the only feature of that scene), diff groups ranked"""
    lines = []
    c = collections.Counter(r['status'] for r in results)
    lines.append('status: ' + ', '.join('%s %d' % kv for kv in sorted(c.items())))
    npl = sum(1 for r in results if r['status'] == 'GENERATED' and r.get('placement'))
    if npl:
        lines.append('  of the GENERATED scenes, %d have pointers into the USC heap that resolve to the same item and offset inside it as macOS but a different heap offset (column placement_differs_from_macos)' % npl)
    lines.append('  layout regime derived from the description (creation order, no capture program read): ' + ', '.join('%s %d' % kv for kv in sorted(collections.Counter(r.get('regime') for r in results if r.get('regime')).items())) + ';  policy_from_capture_program: 0 scenes')
    gen = [r for r in results if r['status'] == 'GENERATED']
    ind = collections.Counter(r['indep'] for r in gen)
    lines.append('  GENERATED %d: independent donor, every check and the props votes withheld (indep yes) %d, own capture only (self) %d, independent run fails a check (diff) %d' % (len(gen), ind['yes'], ind['self'], ind['diff']))
    if gen and gen[0].get('fields'):
        tot = collections.Counter()
        for r in gen:
            tot.update(r['fields'])
        lines.append('  typed leaves of the GENERATED passes (mean per scene): by rule %.0f, by lookup rule %.1f, by layout %.0f, carried with a program (PipelineState / PassProgramProps) %.1f, context %.1f' % tuple(tot[k] / len(gen) for k in ('rule', 'lookup', 'layout', 'carried', 'context')))
        lc = collections.Counter()
        for r in gen:
            lc.update({k: 1 for k in r.get('lookups', {})})
        lines.append('  lookup rules (rules.LOOKUPS: one scene or a table, not general rules), GENERATED scenes that use each: ' + (', '.join('%s %d' % kv for kv in sorted(lc.items())) or 'none'))
    fam = collections.defaultdict(collections.Counter)
    for r in results:
        m = re.match(r'(r\d?)_', r['scene'])
        fam[m.group(1) if m else '?'][r['status']] += 1
    for k in sorted(fam):
        lines.append('family %-3s ' % k + ', '.join('%s %d' % kv for kv in sorted(fam[k].items())))
    feat, sole = collections.Counter(), collections.Counter()
    for r in results:
        if r['status'] == 'UNSUPPORTED':
            for x in set(r['features']):
                feat[x] += 1
            if len(set(r['features'])) == 1:
                sole[r['features'][0]] += 1
    lines.append('')
    lines.append('UNSUPPORTED: features ranked by scenes that list them (sole = scenes where it is the only missing feature)')
    for k, v in feat.most_common():
        lines.append('  %3d  sole %3d  %s' % (v, sole[k], k))
    g = collections.Counter()
    gs = collections.defaultdict(list)
    for r in results:
        if r['status'] == 'DIFF':
            for k in r['groups']:
                g[k] += 1
                gs[k].append(r['scene'])
    lines.append('')
    lines.append('DIFF: object.field groups ranked by number of scenes')
    for k, v in g.most_common(40):
        lines.append('  %3d  %s   (%s)' % (v, k, ', '.join(gs[k][:3])))
    e = [r for r in results if r['status'] == 'ERROR']
    if e:
        lines.append('')
        lines.append('ERROR:')
        for r in e:
            lines.append('  %s: %s' % (r['scene'], r['reasons']))
    return '\n'.join(lines)


def generated(results):
    return sorted(r['scene'] for r in results if r['status'] == 'GENERATED')


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out')
    ap.add_argument('--scenes')
    ap.add_argument('--snapshot', action='store_true', help='rewrite the committed GENERATED snapshot (tests/data/m3_generated.txt)')
    a = ap.parse_args(argv)
    res = run(a.scenes.split(',') if a.scenes else None, progress=True)
    if a.out:
        write_tsv(res, a.out)
    if a.snapshot:
        with open(SNAPSHOT, 'w') as f:
            f.write('\n'.join(generated(res)) + '\n')
    print(summary(res))
    return 0


if __name__ == '__main__':
    sys.exit(main())

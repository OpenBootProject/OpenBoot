#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen M3 hand-over sets: a generated counterpart (gen_<suffix>) of every hardware-proven set (g12_* / b2_* / b3_*) whose scene the builder generates, compared with the proven one.

    python3 -m tools.agxgen.gensets --out ./scratch/agxgen/m3a [--tsv inventory/m3-set-compare.tsv] [--scenes a,b]

Per set: build the scene from its description (default submission context: the generator mode), expected image = the corpus-3 after-pass dump of the render target(s), write
.rpl .crc .exp .txt (pack.write_set), compare with the proven container (cmpset: byte classes corpus / unreached / both_unreached / wrong / omitted, relocation sites, user block).
`wrong` and `omitted` must be 0.  Scenes the scoreboard calls DIFF with the only difference "placement" (the USC-heap offset of the pass-program code records) are included and flagged:
their blobs sit where the donor had them, not where macOS put them; the set is valid for hardware all the same.
Also writes sets.patch (S1 rows of openboot/src/agx_rplfile.c at trunk f6e1ac98, after the 7 M2 rows) and handover.md (the table).
"""
import argparse
import collections
import os
import re
import sys

try:
    from . import blobstore, build as B, cmpset, container as C, decode as DEC, layout as L, pack, reach as RCH, scenecache, scenedesc, scoreboard as SB
except ImportError:
    import blobstore, build as B, cmpset, container as C, pack, scenecache, scenedesc
    import layout as L
    import decode as DEC
    import reach as RCH
    import scoreboard as SB

REPLAY = {'g12': './scratch/agxcap-m5-2026-11-20/replay12', 'b2': './scratch/agxcap-m5-2026-11-20/replay13', 'b3': './scratch/agxcap-m5-2026-11-21/replay14'}
M2_SETS = ['gen_t0', 'gen_rtri', 'gen_t0_cc', 'gen_t0_vp', 'gen_t0_dev', 'gen_rtri_dev', 'gen_t0_cc2']
FIRST_ID = 146                   # after gen_t0_cc2 = 145


def proven_index():
    """[(set name, scene, description)] of the 130 proven sets, in INDEX order"""
    out = []
    for p in SB.INDEX_GLOBS:
        for line in open(p):
            m = re.match(r'id (\d+) (\S+) \((\S+?), (.*?)\): rpl ', line)
            if m:
                out.append((m.group(2), m.group(3), m.group(4)))
    return out


def gen_name(proven):
    return 'gen_' + proven.split('_', 1)[1]


def _hold_reasons(row):
    """why a set is not ready: [str] (empty = ready).  A comparison that did not run, a wrong / omitted byte, a dangling pointer, an unexplained relocation site, a proven segment with content that has no
    counterpart, and a proven byte inside a range the proven set's own pointers reach that the generated set lacks, all hold the set"""
    why = []
    if row['dangling']:
        why.append('dangling pointers: %d' % len(row['dangling']))
    if row['compared'] != 'yes':
        why.append('NOT COMPARED (%s)' % row['compared_why'])
        return why
    if row['wrong']:
        why.append('wrong bytes %d' % row['wrong'])
    if row['omitted']:
        why.append('omitted bytes %d' % row['omitted'])
    if row['reached_missing']:
        why.append('%d bytes the proven set\'s own pointers reach are missing' % row['reached_missing'])
    if row['sites_unexplained']:
        why.append('%d relocation sites without a named class' % len(row['sites_unexplained']))
    if row['unmatched_proven_nonzero']:
        why.append('proven segments with content and no counterpart: %s' % row['unmatched_proven_nonzero'])
    return why


def new_row(name, scene, proven, desc_text):
    return dict(name=name, scene=scene, proven=proven, desc=desc_text, status=None, placement=False, donor='', classes={}, wrong=None, omitted=None, compared='NOT COMPARED', compared_why='not run',
                sites=None, user=[], note=[], files=[], dangling=[], reached_missing=0, sites_unexplained=[], site_class_counts={}, unmatched_proven=[], unmatched_gen=[], unmatched_proven_nonzero=[],
                same_vas=None, hold=[])


def one(scene, proven, desc_text, store, out_dir, write=True, name=None):
    """dict(name, scene, proven, status, placement, donor, classes, wrong, omitted, compared, sites, user_diffs, notes, files, dangling, hold ...).  wrong / omitted are None until a comparison ran
    (compared = 'yes' | 'NOT COMPARED'); a set that fails the dangling-pointer check is not written"""
    row = new_row(name or gen_name(proven), scene, proven, desc_text)
    ev = SB.evaluate(scene, store, indep=False)
    row['status'], row['placement'] = ev['status'], ev['placement']
    if ev['status'] != 'GENERATED' and not (ev['status'] == 'DIFF' and ev['placement']):
        row['note'].append('not generated: %s' % (ev['reasons'] or top(ev)))
        row['compared_why'] = 'not generated'
        return row
    d = scenedesc.load(os.path.join(SB.SCENES, scene + '.json'))
    built = B.build(d, store)
    row['donor'] = built.donor
    cap = os.path.join(scenecache.ROOTS['3'], scene)
    s = scenecache.load(cap)
    cp = DEC.decode_pass(s, canonical=True)
    row['dangling'] = RCH.pass_dangling(built, s, cp.rolemap, cp, SB.variant_prefix(store, scene))
    am_cap = L.canon_addr_map(s, cp.rolemap)
    csp, cptrs, cscan = RCH.capture_space(s, cp.rolemap, am_cap, DEC.encode_pass(cp, am_cap), SB.variant_prefix(store, scene), RCH.buffer_cuts(built))
    R_cap = RCH.closure(csp, cptrs, cscan)
    if row['dangling']:                                                  # a pointer into content the builder did not write: the set is not written
        row['note'].append('REFUSED: dangling pointers %s' % '; '.join('%s+0x%x -> %s+0x%x (%s)' % (x.ptr.src_role or 'command', x.ptr.src_off, x.ptr.dst_role, x.ptr.dst_off, x.why) for x in row['dangling'][:4]))
        row['compared_why'] = 'refused: dangling pointers'
        row['hold'] = _hold_reasons(row)
        return row
    post = pack.post_image(cap, built)
    notes = ['expected image: after-pass dump of capture %s (corpus 3)' % scene, 'counterpart of the hardware-proven set %s' % proven]
    if row['placement']:
        notes.append('PLACEMENT ONLY: the pass-program code records sit at the donor\'s USC-heap offsets, not where macOS put them for this scene (the only difference to the capture)')
    row['files'] = pack.write_set(built, out_dir, row['name'], post, notes) if write else []
    pk = pack.make_container(built, row['name'])
    prov_path = os.path.join(REPLAY[proven.split('_')[0]], proven + '.rpl')
    proven_c = C.Container.read(prov_path, strict=False)
    row['pk'] = pk
    row['same_vas'] = [(x.gpu, x.size) for x in pk.container.segments] == [(x.gpu, x.size) for x in proven_c.segments]
    cdang = RCH.container_dangling(pk.container, proven_c, RCH.runtime_ranges(built))
    if cdang:
        row['dangling'] = cdang
        row['note'].append('REFUSED: the packed container has dangling pointers %s' % '; '.join('%s+0x%x -> %s+0x%x (%s)' % (x.ptr.src_role or 'user', x.ptr.src_off, x.ptr.dst_role, x.ptr.dst_off, x.why) for x in cdang[:4]))
        row['compared_why'] = 'refused: dangling pointers'
        row['hold'] = _hold_reasons(row)
        return row
    written = {}
    for r, w in pk.pools.written.items():
        seg = [x for x in pk.container.segments if x.gpu == pk.addr_map[r]]
        if seg:
            written[seg[0].gpu] = bytes(w[:seg[0].size]) + bytes(max(0, seg[0].size - len(w)))
    pairs = None
    try:
        cm = cmpset.compare(pk.container, proven_c, s, written, cuts=RCH.buffer_cuts(built))
        row['note'].append('paired by VA (same pool VAs as the proven set)')
    except ValueError:
        try:
            um = {}
            pairs, anchors = cmpset.role_pairs(pk.container, pk.segroles, proven_c, allow_extra=True, unmatched=um)
            ab = {}
            for r_ in pk.container.relocs:
                if r_.seg >= 0:
                    ab.setdefault(r_.seg, set()).update(range(r_.off, r_.off + C.SITE_WIDTH[r_.kind]))
            for sk in pk.skipped:                                 # pointer words the container cannot hold (depth-bias / scissor heap-relative words, header and trailer sites)
                if sk.where in pk.segroles:
                    ab.setdefault(pk.segroles.index(sk.where), set()).update(range(sk.offset, sk.offset + 8))
            cm = cmpset.compare(pk.container, proven_c, s, written, pairs, ab, RCH.buffer_cuts(built))
            row['note'].append('segments paired by ROLE (anchors from the proven user block: %s; the proven set\'s pools sit at other VAs than the capture layout); the capture is the third witness at the generated VAs' % ', '.join(anchors))
        except ValueError as e:
            gs = [(x.gpu, x.size) for x in pk.container.segments]
            ps = [(x.gpu, x.size) for x in proven_c.segments]
            row['note'].append('segments cannot be paired by role: %s (generated %d segments, proven %d)' % (e, len(gs), len(ps)))
            row['compared_why'] = 'segments cannot be paired by role: %s' % str(e)[:100]
            fb = fallback_compare(built, row['name'], pk, proven_c)
            if fb is not None:
                row['classes'] = fb
                row['note'].append('byte compare at the PROVEN set\'s pool VAs only (no third witness, not a comparison): %s' % fb)
            row['hold'] = _hold_reasons(row)
            return row
    if row['placement']:                           # omitted bytes inside pointer words (esl pairs into moved code records) are placement as well
        ab2 = {}
        for r_ in pk.container.relocs:
            if r_.seg >= 0:
                ab2.setdefault(r_.seg, set()).update(range(r_.off, r_.off + C.SITE_WIDTH[r_.kind]))
        for sg in cm.segments:
            om = sg['runs'].get('omitted') or []
            if om and sg['gpu'] != pk.addr_map.get('USC_HEAP') and all(k in ab2.get(sg['index'], ()) for o_, n_ in om for k in range(o_, o_ + n_)):
                sg['counts']['placement'] = sg['counts'].get('placement', 0) + sg['counts'].pop('omitted')
    if row['placement']:                           # placement-only scene: the omitted bytes of the USC heap are the pass-program code records at other offsets (all pointers follow); counted as their own class
        usc = pk.addr_map.get('USC_HEAP')
        for sg in cm.segments:
            if sg['gpu'] == usc and sg['counts'].get('omitted'):
                sg['counts']['placement'] = sg['counts'].pop('omitted')
    # `unreached` was decided by authorship (the builder wrote nothing there); decide it by reachability: a byte inside a range the PROVEN set's own relocation graph reaches is not unreached
    Rp, proles = cm.proven_reach
    pj = {i: j for i, j in cm.pairs}
    for sg in cm.segments:
        un = sg['runs'].get('unreached') or []
        if not un:
            continue
        j = pj[sg['index']]
        rr = Rp.ranges.get(proles[j], ())
        rt_ = RCH.runtime_ranges(built).get(pk.segroles[sg['index']], ())
        pre = sum(1 for o_, n_ in un for k in range(o_, o_ + n_) if RCH.inside(sorted(rt_), k))         # the pre-pass image of a sub-range render target: the monitor writes it from the .exp
        if pre:
            sg['counts']['unreached'] -= pre
            sg['counts']['exp_prefill'] = sg['counts'].get('exp_prefill', 0) + pre
        rc = R_cap.ranges.get(pk.segroles[sg['index']], ())
        cor = sum(1 for o_, n_ in un for k in range(o_, o_ + n_) if RCH.inside(rr, k) and not RCH.inside(rc, k) and not RCH.inside(sorted(rt_), k))
        if cor:                                              # the proven set (corpus 1 / 2) reaches it through its own code placement, the capture's pointers do not: corpus placement, the capture is the witness
            sg['counts']['unreached'] -= cor
            sg['counts']['corpus_reach'] = sg['counts'].get('corpus_reach', 0) + cor
        hit = sum(1 for o_, n_ in un for k in range(o_, o_ + n_) if RCH.inside(rr, k) and RCH.inside(rc, k) and not RCH.inside(sorted(rt_), k))
        if hit and not (row['placement'] and sg['gpu'] == pk.addr_map.get('USC_HEAP')):
            sg['counts']['unreached'] -= hit
            sg['counts']['reached_missing'] = sg['counts'].get('reached_missing', 0) + hit
            row['reached_missing'] += hit
            sg.setdefault('reached_runs', []).extend((o_, n_) for o_, n_ in un if any(RCH.inside(rr, k) for k in range(o_, o_ + n_)))
    tot = collections.Counter()
    for sg in cm.segments:
        tot.update({k: v for k, v in sg['counts'].items() if v})
    row['classes'] = dict(tot)
    row['wrong'], row['omitted'] = tot.get('wrong', 0), tot.get('omitted', 0)
    row['compared'] = 'yes'
    row['compared_why'] = ''
    if row['omitted'] and row['placement']:
        row['note'].append('omitted bytes = the pass-program code records sit elsewhere in the USC heap than in the capture / proven set (placement-only scene)')
    row['sites'] = (len(cm.sites['both']), len(cm.sites['proven_only']), len(cm.sites['gen_only']))
    row['user'] = [f for f, a, b in cm.user]
    row['site_class_counts'] = dict(collections.Counter(c or 'UNEXPLAINED' for _, _, c in cm.site_classes))
    row['sites_unexplained'] = [(side, key) for side, key, c in cm.site_classes if c is None]
    row['unmatched_proven'] = cm.unmatched_proven
    row['unmatched_gen'] = cm.unmatched_gen
    row['unmatched_proven_nonzero'] = [(j, hex(g), hex(sz), nz) for j, g, sz, k, nz in cm.unmatched_proven if nz]
    row['cm'] = cm
    row['hold'] = _hold_reasons(row)
    return row


def fallback_compare(built, name, pk, proven):
    """the generated container re-made at the proven set's segment VAs (pairing segments in order when the size lists are equal), then byte by byte: same / differs where the builder
    wrote the byte / proven non-zero byte the builder did not write.  None when the segment lists cannot be paired"""
    if [s.size for s in pk.container.segments] != [s.size for s in proven.segments]:
        return None
    am = {role: proven.segments[i].gpu for i, role in enumerate(pk.segroles)}
    for role in built.layout.roles():
        am.setdefault(role, built.addr_map()[role])
    try:
        pk2 = pack.make_container(built, name, am)
    except Exception:
        return None
    cnt = collections.Counter()
    for i, (g, p) in enumerate(zip(pk2.container.segments, proven.segments)):
        gb, pb = cmpset._full(g), cmpset._full(p)
        role = pk2.segroles[i]
        w = pk2.pools.written.get(role)
        for k in range(g.size):
            if gb[k] == pb[k]:
                continue
            if w is not None and k < len(w) and w[k]:
                cnt['written_differs'] += 1
            elif pb[k]:
                cnt['proven_unreached'] += 1
            else:
                cnt['generated_only'] += 1
    return dict(cnt)


def top(ev):
    return ' | '.join('%s x%d' % kv for kv in ev['groups'].most_common(3))


def patch_text(names, with_m2):
    """unified diff of openboot/src/agx_rplfile.c at trunk f6e1ac98 adding S1 rows: after b3_fbclossy (with_m2: the 7 M2 rows first) or after gen_t0_cc2 (M2 patch applied)"""
    rows = ''.join('    S1("%s")\n' % n for n in names)
    if with_m2:
        body = ('--- a/openboot/src/agx_rplfile.c\n+++ b/openboot/src/agx_rplfile.c\n@@ -216,7 +216,%d @@\n     S1("b3_astc8")\n     S1("b3_astchdr")\n     S1("b3_fbcoff")\n-    S1("b3_fbclossy");\n'
                % (7 + len(names) + 3 + 1 - 3 + 0))
        allrows = M2_SETS + list(names)
        add = ['+    S1("b3_fbclossy")\n'] + ['+    S1("%s")\n' % n for n in allrows[:-1]] + ['+    S1("%s");\n' % allrows[-1]]
        n_new = 3 + len(add) + 3
        body = ('--- a/openboot/src/agx_rplfile.c\n+++ b/openboot/src/agx_rplfile.c\n@@ -216,7 +216,%d @@\n     S1("b3_astc8")\n     S1("b3_astchdr")\n     S1("b3_fbcoff")\n-    S1("b3_fbclossy");\n'
                % (n_new - 0)) + ''.join(add) + ' #undef S1\n #define AGX_RPLF_NSET3 (sizeof sets3 / sizeof sets3[0])\n \n'
        return fix_hunk(body, 216, 7, n_new)
    ctx_before = ['     S1("b3_fbclossy")\n'] + ['     S1("%s")\n' % n for n in M2_SETS[:-1]]
    add_lines = ['-    S1("gen_t0_cc2");\n', '+    S1("gen_t0_cc2")\n'] + ['+    S1("%s")\n' % n for n in names[:-1]] + ['+    S1("%s");\n' % names[-1]]
    ctx = ctx_before[-3:]
    start = 223
    n_old = len(ctx) + 1 + 3
    n_new = len(ctx) + len(add_lines) - 1 + 3
    body = '--- a/openboot/src/agx_rplfile.c\n+++ b/openboot/src/agx_rplfile.c\n@@ -%d,%d +%d,%d @@\n' % (start, n_old, start, n_new) + ''.join(ctx) + ''.join(add_lines) + ' #undef S1\n #define AGX_RPLF_NSET3 (sizeof sets3 / sizeof sets3[0])\n \n'
    return body


def patch_text_after(names, prev):
    """unified diff adding S1 rows after the last row of an earlier patch (`prev` = every name already in sets1[], in order: M2 + earlier milestones); applies on top of those patches"""
    ctx = ['     S1("%s")\n' % n for n in prev[-4:-1]]
    add = ['-    S1("%s");\n' % prev[-1], '+    S1("%s")\n' % prev[-1]] + ['+    S1("%s")\n' % n for n in names[:-1]] + ['+    S1("%s");\n' % names[-1]]
    n_old, n_new = len(ctx) + 1 + 3, len(ctx) + len(add) - 1 + 3
    start = 216 + len(prev)          # the row gen_t0_vp is at line 223 in the M2-patched file (prev index 3): line of prev[i] = 220 + i, the context starts at prev[-4]
    return '--- a/openboot/src/agx_rplfile.c\n+++ b/openboot/src/agx_rplfile.c\n@@ -%d,%d +%d,%d @@\n' % (start, n_old, start + 0, n_new) + ''.join(ctx) + ''.join(add) + ' #undef S1\n #define AGX_RPLF_NSET3 (sizeof sets3 / sizeof sets3[0])\n \n'


def fix_hunk(body, start, n_old, n_new):
    head, rest = body.split('@@ ', 1)[0], body.split('@@ ', 1)[1].split('\n', 1)[1]
    return head + '@@ -%d,%d +%d,%d @@\n' % (start, n_old, start, n_new) + rest


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--tsv')
    ap.add_argument('--scenes')
    ap.add_argument('--skip', action='append', default=[], help='directory of an earlier milestone: sets whose gen_<name>.rpl exists there are not rewritten (and are the rows of the patch to apply first)')
    ap.add_argument('--first-id', type=int, default=FIRST_ID)
    ap.add_argument('--verify', default='', help='comma list of set names written by an earlier milestone: compared again (into --out/verify/), not part of the patch')
    ap.add_argument('--label', default='M3a')
    a = ap.parse_args(argv)
    prev = list(M2_SETS)
    for d_ in a.skip:
        import glob
        prev += sorted(os.path.basename(f)[:-4] for f in glob.glob(os.path.join(d_, 'gen_*.rpl')))
    os.makedirs(a.out, exist_ok=True)
    store = blobstore.Store().load()
    want = set(a.scenes.split(',')) if a.scenes else None
    rows, seen = [], {}
    for proven, scene, text in proven_index():
        if want and scene not in want:
            continue
        nm = gen_name(proven)
        if nm in seen:
            if seen[nm] != scene:
                raise SystemExit('name collision %s: %s and %s' % (nm, seen[nm], scene))
            rows[-1].setdefault('also', []).append(proven) if rows and rows[-1]['name'] == nm else None
            continue
        seen[nm] = scene
        if nm in M2_SETS or (a.skip and nm in prev):
            r = new_row(nm, scene, proven, text)
            r.update(status='M2', note=['already written by an earlier milestone: not rewritten'], m2=True, compared='not run here (earlier milestone)')
            rows.append(r)
            continue
        try:
            r = one(scene, proven, text, store, a.out)
        except Exception as e:
            r = new_row(nm, scene, proven, text)
            r.update(status='ERROR', note=['ERROR %s: %s' % (type(e).__name__, str(e)[:160])], compared_why='error')
        rows.append(r)
        sys.stderr.write('%-22s %-26s %s %s\n' % (r['name'], scene, r['status'], ('wrong=%s omitted=%s %s hold=%s' % (r['wrong'], r['omitted'], r['classes'], r['hold'])) if r['classes'] or r['files'] else r['note']))
    held = [r for r in rows if r['files'] and r['hold']]
    for r in held:                                  # a hold reason (see _hold_reasons): not ready, files moved to held/
        hd = os.path.join(a.out, 'held')
        os.makedirs(hd, exist_ok=True)
        for f_ in r['files']:
            if os.path.exists(f_):
                os.replace(f_, os.path.join(hd, os.path.basename(f_)))
        r['held'] = True
    done = [r for r in rows if r['files'] and not r.get('held')]
    names = [r['name'] for r in done]
    if a.tsv:
        with open(a.tsv, 'w') as f:
            f.write('name\tscene\tproven\tstatus\tplacement_only\tdonor\tcompared\twrong\tomitted\tclasses\tsites_both\tsites_proven_only\tsites_gen_only\tsite_classes\tdangling\tunmatched_proven\thold\tuser_block_diffs\tnote\n')
            for r in rows:
                s = r['sites'] or ('', '', '')
                f.write('\t'.join(str(x) for x in (r['name'], r['scene'], r['proven'], r['status'], r['placement'], r['donor'], r['compared'] if not r.get('m2') else 'not run here', 'NOT COMPARED' if r['wrong'] is None else r['wrong'], 'NOT COMPARED' if r['omitted'] is None else r['omitted'], r['classes'], s[0], s[1], s[2], r['site_class_counts'], len(r['dangling']), len(r['unmatched_proven']), '; '.join(r['hold']), ','.join(r['user']), '; '.join(r['note']))) + '\n')
    if not names:
        names = ['gen_none']
    with open(os.path.join(a.out, 'sets.patch'), 'w') as f:
        f.write('# sets.patch: S1 rows of the agxgen %s sets (ids continue after the rows of the earlier milestones; the first %s set is %d at trunk f6e1ac98)\n' % (a.label, a.label, a.first_id))
        f.write('# against openboot/src/agx_rplfile.c of a development stream f6e1ac98 WITH the earlier patches applied (%s)\n' % (', '.join(a.skip) or './scratch/agxgen/m2/sets.patch'))
        f.write('# ids are positions in sets1[]: identify the sets by NAME; renumber if other sets took ids in between\n')
        f.write(patch_text_after(names, prev) if a.skip else patch_text(names, False))
    with open(os.path.join(a.out, 'sets-with-m2.patch'), 'w') as f:
      if not a.skip:
        f.write('# sets-with-m2.patch: the 7 M2 rows and the M3a rows in one patch against the unpatched openboot/src/agx_rplfile.c of f6e1ac98\n')
        f.write(patch_text(names, True))
    with open(os.path.join(a.out, 'handover.md'), 'w') as f:
        f.write(handover(rows, a.first_id, a.label))
    nm2 = sum(1 for r in rows if r.get('m2'))
    print('%d sets written (+%d already M2), %d proven sets without a generated counterpart' % (len(done), nm2, len(rows) - len(done) - nm2))
    return 0


def handover(rows, first_id=FIRST_ID, label='M3a'):
    L = ['# agxgen %s hand-over: generated sets (ids at trunk f6e1ac98 start at %d; identify by NAME)' % (label, first_id), '',
         '| id | name | source scene | proven counterpart | what it proves | expected verdict | unusual |', '|---|---|---|---|---|---|---|']
    i = first_id
    for r in rows:
        if not r['files'] or r.get('held'):
            continue
        unusual = []
        if r['placement']:
            unusual.append('placement only: pass programs at the donor\'s heap offsets')
        if r['donor'] == r['scene']:
            unusual.append('donor = the scene itself (blobs keyed by pipeline / pass key, no other scene has the key)')
        if r['wrong'] is None:
            unusual.append('NOT COMPARED with the proven set')
        elif r['wrong'] or r['omitted']:
            unusual.append('wrong/omitted bytes %d/%d (%s)' % (r['wrong'], r['omitted'], 'placement-only scene: code record offsets' if r['placement'] else 'INVESTIGATE'))
        if 'depth' in r['desc'] or 'stencil' in r['desc']:
            unusual.append('two compared targets (depth + color0)')
        L.append('| %d | %s | %s | %s | %s | render targets equal to the macOS dump (same compare as %s) | %s |' % (i, r['name'], r['scene'], r['proven'], r['desc'], r['proven'], '; '.join(unusual) or '-'))
        i += 1
    H = [r for r in rows if r.get('held')]
    if H:
        L += ['', '## Held back (not ready: written to held/, not in sets.patch)', '', '| name | source scene | proven counterpart | cause |', '|---|---|---|---|']
        for r in H:
            cause = '; '.join(r['hold']) or 'held'
            L.append('| %s | %s | %s | %s |' % (r['name'], r['scene'], r['proven'], cause))
    return '\n'.join(L) + '\n'


if __name__ == '__main__':
    sys.exit(main())

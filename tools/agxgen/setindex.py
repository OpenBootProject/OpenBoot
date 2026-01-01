#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen set index: ONE current index and ONE set-table patch over every batch directory of ./scratch/agxgen (stream agxgen, task of 2026-11-21).

    python3 -m tools.agxgen.setindex --out ./scratch/agxgen/all/

Reads (changes nothing): every .rpl under the batch directories (m2 m3a m3b m3c m3d fix1 sz m3e m3f m4 m4b m5a and the held/ sub-directories), their .crc / .exp / .rgba / .mask sidecars, the batch hand-over
tables, the fix-pass-1 audit (inventory/sets-audit.tsv), the hand-over for the hardware run (RESULTS sections) and a development stream file openboot/src/agx_rplfile.c at 0a2396fc
(one file, passed to this tool as --base-c; default: git show from the read-only worktree).

Writes into --out only: index.tsv, superseded.tsv, sets.patch, README.md and (symlinks) sets/<name>.<ext> to the files of the current sets.  No set file is rebuilt, rewritten, moved or deleted.

Every current set is re-checked from its files: the container reads (strict) and re-writes to the same bytes, the .crc sidecar equals the crc32 of the file, the .exp exists, and the pointer graph
of the container itself has no dangling pointer (reach.container_dangling; a sub-range render target that the monitor writes at run time is applied the way audit.py applies it).  A set that fails any of
this is `hold` with the reason in the index, not dropped.
"""
import argparse
import collections
import difflib
import glob
import importlib
import os
import re
import subprocess
import sys

try:
    from . import blobstore, build as B, container as C, gensets, reach as RCH, scenedesc, scoreboard as SB
except ImportError:
    import blobstore
    import build as B
    import container as C
    import gensets
    import reach as RCH
    import scenedesc
    import scoreboard as SB

SETS_ROOT = './scratch/agxgen'
BATCHES = ('m2', 'm3a', 'm3b', 'm3c', 'm3d', 'fix1', 'sz', 'm3e', 'm3f', 'm4', 'm4b', 'm5a', 'm5b', 'm5c', 'm5d')
UEFI = '2026-11-21-agxgen'
DEFAULT_AUDIT = UEFI + '/inventory/sets-audit.tsv'
DEFAULT_HANDOVER = UEFI + '/HANDOVER-FOR-HW.md'
DEFAULT_PIN = SETS_ROOT + '/all/index.tsv'          # the index the hardware run runs from: its ids are kept (assign_ids, pinned)
GPUGEN_WORKTREE = '<repo>'
BASE_COMMIT = '0a2396fc'
TABLE_FILE = 'openboot/src/agx_rplfile.c'
FIRST_SETS1_ID = 9            # 5 container names + 3 merged triangle sets precede the packed S1() rows
M2_ROWS = ('gen_t0', 'gen_rtri', 'gen_t0_cc', 'gen_t0_vp', 'gen_t0_dev', 'gen_rtri_dev', 'gen_t0_cc2')    # ids 139..145 of the hardware branch
M2_RUN = ('gen_rtri', 'gen_t0', 'gen_t0_vp', 'gen_t0_cc', 'gen_t0_cc2')        # m2 hand-over run order; the two _dev sets only if a plain set fails
M2_BISECT = ('gen_t0_dev', 'gen_rtri_dev')
GEO = ('gen_geo10k', 'gen_geo100k', 'gen_geo1m')
MSAA = ('gen_ms4', 'gen_ms2', 'gen_ms8', 'gen_smask', 'gen_a2c', 'gen_ms4smask', 'gen_ms4sr', 'gen_ms4dep')
SIDE_EXT = ('crc', 'exp', 'txt', 'json', 'rgba', 'mask')
NAME_RE = re.compile(r'^gen_[A-Za-z0-9_]+$')
MAX_NAME = 44                   # the longest name any existing patch puts into the table (gen_c2_g10_s8_three_draws_invert_dec_replace)

CLASS_TEXT = {1: 'm2 controls and the size ladder', 2: 'independent donor, proven pool VAs', 3: 'own capture, proven pool VAs', 4: 'earlier render pass (m3e)', 5: 'other pool VAs',
              6: 'MSAA family', 7: 'placement-only', 8: 'combinations (m4, m4b), each after the set of its nearest scene', 9: 'held (do not run)', 10: 'bisect only (m2 *_dev)'}
KINDS = ('capture counterpart', 'variant', 'combination', 'size ladder')


def _mod(name):
    """a module of this package, imported the way the running mode wants it (python -m tools.agxgen.setindex: relative; flat under pytest)"""
    if not __package__:             # flat mode: m4.checks / m4b.* import `tools.agxgen.*` absolutely, which needs the repository root on the path (without it the failed import was swallowed by
        root = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))      # Checker.runtime and the m4 combinations were held for "dangling pointers")
        if root not in sys.path:
            sys.path.insert(0, root)
    return importlib.import_module(('.' + name) if __package__ else name, package=__package__ or None)


# ---------------------------------------------------------------- inputs
def read_tsv(path):
    rows = []
    with open(path) as f:
        head = f.readline().rstrip('\n').split('\t')
        for line in f:
            p = line.rstrip('\n').split('\t')
            rows.append(dict(zip(head, p + [''] * (len(head) - len(p)))))
    return rows


def md_tables(text):
    """[(header cells, [row cells])] of every markdown table of a text"""
    out, cur = [], None
    for line in text.split('\n'):
        if line.startswith('|'):
            cells = [c.strip() for c in line.strip().strip('|').split('|')]
            if cur is None:
                cur = [cells, []]
            elif all(re.match(r'^:?-+:?$', c) for c in cells):
                continue
            else:
                cur[1].append(cells)
        elif cur is not None:
            out.append(tuple(cur))
            cur = None
    if cur is not None:
        out.append(tuple(cur))
    return out


def handover_tables(batch):
    p = os.path.join(SETS_ROOT, batch, 'handover.md')
    return md_tables(open(p).read()) if os.path.exists(p) else []


def scene_table():
    """{set name: (source scene, proven counterpart)} from the hand-over tables of m3a .. m3e"""
    out = {}
    for b in ('m3a', 'm3b', 'm3c', 'm3d', 'm3e'):
        for head, rows in handover_tables(b):
            if 'name' in head and 'source scene' in head and 'proven counterpart' in head:
                i, j, k = head.index('name'), head.index('source scene'), head.index('proven counterpart')
                for r in rows:
                    out[r[i]] = (r[j], r[k])
    return out


def parse_m3f():
    """({new name: dict(old, cls, same_vas, compared, wo, note)}, {unchanged name: same_vas})"""
    new, same = {}, {}
    for head, rows in handover_tables('m3f'):
        if 'new file' in head:
            for r in rows:
                d = dict(zip(head, r))
                old = re.sub(r' \(.*\)$', '', d['replaces'])
                new[d['new file']] = dict(old=old, cls=d['class'], same_vas=d['same VAs as proven (old file / new)'].split('/')[-1].strip(), compared=d['compared'], wo=d['wrong / omitted'],
                                          note=d['note'], rank=int(d['run order']))
        elif 'result' in head and 'why' in head:
            for r in rows:
                m = re.search(r'same VAs as proven: (\w+)', r[3])
                same[re.sub(r' \(.*\)$', '', r[0])] = m.group(1) if m else ''
    return new, same


def parse_m4b():
    """({name: run position}, {name: launches text}) from the m4b hand-over"""
    pos, launches = {}, {}
    for head, rows in handover_tables('m4b'):
        if 'set' in head and 'cat' in head and '#' in head:
            for r in rows:
                pos[r[head.index('set')]] = int(r[0])
        elif 'set' in head and 'launches (own / joined scene:launch)' in head:
            for r in rows:
                launches[r[0]] = r[head.index('launches (own / joined scene:launch)')]
    return pos, launches


def parse_results(text):
    """{set: verdict text} from the RESULTS sections of the hand-over for hardware (a row `| gen_x | id | label | PASS ... |`)"""
    out = {}
    sec = None
    for line in text.split('\n'):
        m = re.match(r'^## RESULTS (batch \S+)', line)
        if m:
            sec = m.group(1)
            continue
        if line.startswith('## '):
            sec = None
        if sec and line.startswith('| gen_'):
            c = [x.strip() for x in line.strip().strip('|').split('|')]
            name, v = c[0], c[-1]
            if v.startswith('PASS'):
                out[name] = 'PASS (%s)' % sec
            elif 'byte verdict FAIL' in v and 'PIXELS' in v:
                out[name] = 'byte FAIL, pixels right (%s)' % sec
            elif 'FAIL' in v:
                out[name] = 'FAIL (%s)' % sec
            else:
                out[name] = '%s (%s)' % (v[:60], sec)
    return out


def base_c(path=None):
    if path:
        return open(path).read()
    return subprocess.check_output(['git', '-C', GPUGEN_WORKTREE, 'show', '%s:%s' % (BASE_COMMIT, TABLE_FILE)]).decode()


def s1_rows(text):
    return re.findall(r'^\s*S1\("([^"]*)"\)', text, re.M)


def patch_rows(path):
    return re.findall(r'^\+\s*S1\("([^"]*)"\)', open(path).read(), re.M)


def sz_rows():
    """the 19 rows sz/sets.patch adds (its first + line re-adds gen_t0_cc2 without the closing semicolon: not a new row)"""
    rows = [n for n in patch_rows(os.path.join(SETS_ROOT, 'sz', 'sets.patch')) if n not in M2_ROWS]
    assert len(rows) == 19 and all(n.startswith('gen_sz_') for n in rows), rows
    return rows


# ---------------------------------------------------------------- scan, supersede
def scan():
    """[(directory label, name, path)] of every .rpl under the batch directories, held/ included"""
    out = []
    for b in BATCHES:
        for sub in ('', 'held'):
            d = os.path.join(SETS_ROOT, b, sub) if sub else os.path.join(SETS_ROOT, b)
            for p in sorted(glob.glob(os.path.join(d, '*.rpl'))):
                out.append((b + ('/' + sub if sub else ''), os.path.basename(p)[:-4], p))
    return out


def supersession(files, m3f_new):
    """({(dir, name): (replaced by 'dir/name', reason)}) for every file that is no longer current"""
    names = collections.defaultdict(list)
    for d, n, p in files:
        names[n].append(d)
    sup = {}
    fix1 = {n for d, n, p in files if d == 'fix1'}
    why_fix1 = {'gen_2draw': 'its first draw\'s shader-load pointers (USC+0x2740, USC+0x2800) and the vertex ESL pointer (ETAB+0x1a0) land on zero bytes: 3 dangling pointers (HANDOVER correction 1, fix1-report); do not run',
                'gen_fbclossy': 'it did not map the lossy target\'s pool 0x10000058000 (0x14000 bytes) that the proven set\'s pointers name (fix1-report)'}
    for n in sorted(fix1):
        old = n[:-3]
        for d in names.get(old, []):
            if not d.endswith('held'):
                sup[(d, old)] = ('fix1/' + n, why_fix1.get(old, 'rebuilt in fix pass 1'))
    for n, m in sorted(m3f_new.items()):
        old = m['old']
        for d in names.get(old, []):
            if d.endswith('held'):
                continue
            why = 'm3f rebuild at the proven pool VAs (same VAs old / new: %s)' % ('no / ' + m['same_vas'])
            if old == 'gen_ms4dep':
                why = 'held in fix1: 28 relocation sites without a named class (private multisample surfaces in the opposite order of the proven set); m3f rebuild lays the colour surface first and clears it'
            sup[(d, old)] = ('m3f/' + n, why + '; ' + m['note'])
    # m5a: a set with the suffix _r2 / _r3 replaces the set of the same name without it (an _r3 also the _r2); the old file stays on disk and is listed here
    for d, n, p in files:
        m = re.match(r'^(gen_.+)_r([2-9])$', n)
        if d not in ('m5a', 'm5b', 'm5c', 'm5d') or not m:
            continue
        reasons = {c[0]: c[3] for c in _mod('m5a_sets').CORRECTED + _mod('m5b_sets').CORRECTED + _mod('m5c_sets').CORRECTED + _mod('m5d_sets').CORRECTED}
        for k in range(2, int(m.group(2))):
            for d2 in names.get('%s_r%d' % (m.group(1), k), []):
                sup[(d2, '%s_r%d' % (m.group(1), k))] = (d + '/' + n, 'corrected again in ' + d)
        for d2 in names.get(m.group(1), []):
            if not d2.endswith('held'):
                why = [v for k2, v in reasons.items() if k2 == m.group(1)]
                sup[(d2, m.group(1))] = (d + '/' + n, d + ' correction: ' + (why[0] if why else 'rebuilt with the rules of the answers Q16..Q20') + ' (the old file is not touched; do not run it)')
    # held copies: earlier builds kept in a held/ directory
    for d, n, p in files:
        if not d.endswith('/held'):
            continue
        parent = d[:-len('/held')]
        final = None
        for d2 in names[n]:
            if not d2.endswith('held') and d2 != d:
                final = d2
        if final is None:
            sup[(d, n)] = ('', 'held copy without a live file of the same name')
            continue
        live = sup.get((final, n), (final + '/' + n, ''))[0]
        same = open(p, 'rb').read() == open(os.path.join(SETS_ROOT, final, n + '.rpl'), 'rb').read()
        if d.startswith('m3b'):
            sup[(d, n)] = (live, 'held in batch m3b (proven counterpart at other pool VAs, byte comparison could not pair); re-issued as ready in m3c (%s file)%s' %
                           ('identical' if same else 'different', '' if live == final + '/' + n else '; the m3c file is itself replaced by ' + live))
        else:
            sup[(d, n)] = (live, 'earlier build of batch %s kept in held/ (%s to %s/%s)' %
                           (parent, 'identical' if same else 'different', final, n))
    return sup


# ---------------------------------------------------------------- re-check from the files
class Checker(object):
    def __init__(self):
        self._store = None
        self._cls = {}

    def store(self):
        if self._store is None:
            self._store = blobstore.Store().load()
        return self._store

    def donor_class(self, scene):
        if scene not in self._cls:
            try:
                ev = SB.evaluate(scene, self.store(), indep=True)
                self._cls[scene] = {'yes': 'independent donor', 'self': 'own capture'}.get(ev.get('indep'), 'own capture')
            except Exception:
                self._cls[scene] = ''
        return self._cls[scene]

    def runtime(self, name, scene, batch):
        """render-target ranges the monitor writes at run time (sub-range targets), from the set's own description: None when it cannot be built"""
        try:
            if batch == 'm4':
                M4C = _mod('m4.checks')
                return RCH.runtime_ranges(M4C.build_combo(name[len('gen_c_'):])[1])
            if batch == 'm4b':
                M4BM, M4BR = _mod('m4b.make'), _mod('m4b.run')
                return RCH.runtime_ranges(M4BR.build_spec(M4BM.SPECS[name[len('gen_c2_'):]])[1])
            if scene:
                return RCH.runtime_ranges(B.build(scenedesc.load(os.path.join(SB.SCENES, scene + '.json')), self.store()))
        except Exception:
            return None
        return None

    def check(self, path, name, scene, proven, batch):
        """(list of hold reasons, dangling count, note)"""
        why = []
        blob = open(path, 'rb').read()
        base = path[:-4]
        try:
            c = C.Container.read(path)
            if c.to_bytes() != blob:
                why.append('container does not re-write to the same bytes')
        except Exception as e:
            return ['container read failed: %s: %s' % (type(e).__name__, str(e)[:80])], '', ''
        try:
            if C.parse_crc(open(base + '.crc', 'rb').read()) != C.crc32(blob):
                why.append('.crc does not match the file')
        except Exception as e:
            why.append('.crc unreadable: %s' % type(e).__name__)
        if not os.path.exists(base + '.exp'):
            why.append('.exp missing')
        d = RCH.container_dangling(c)
        note = ''
        if d:
            ref = None
            if proven:
                try:
                    ref = C.Container.read(os.path.join(gensets.REPLAY[proven.split('_')[0]], proven + '.rpl'), strict=False)
                except Exception:
                    ref = None
            rt = self.runtime(name, scene, batch)
            d2 = RCH.container_dangling(c, ref, rt)
            if batch in ('m4', 'm4b') and d2:
                try:
                    M4M, AU = _mod('m4.make'), _mod('audit')
                    if batch == 'm4':
                        cb = M4M.COMBOS[name[len('gen_c_'):]]
                        near = cb.nearest or cb.base
                    else:
                        near = _mod('m4b.make').SPECS[name[len('gen_c2_'):]].nearest
                    if near:
                        shared = AU._capture_dangling_targets(near, self.store())
                        d2 = [x for x in d2 if (x.ptr.dst_role, x.ptr.dst_off) not in shared]
                except Exception:
                    pass
            note = 'plain graph %d; after the proven set\'s own pointers and run-time render-target ranges %d' % (len(d), len(d2))
            d = d2
        if d:
            why.append('%d dangling pointers by the set\'s own relocation graph: %s' % (len(d), '; '.join('%s+0x%x -> %s+0x%x' % (x.ptr.src_role or 'user', x.ptr.src_off, x.ptr.dst_role, x.ptr.dst_off) for x in d[:3])))
        return why, len(d), note


# ---------------------------------------------------------------- the index
def build_rows(audit_path=DEFAULT_AUDIT, handover_path=DEFAULT_HANDOVER, progress=None):
    """(current rows, superseded rows): everything the index says, in run order"""
    files = scan()
    m3f_new, m3f_same = parse_m3f()
    sup = supersession(files, m3f_new)
    audit = {r['name']: r for r in read_tsv(audit_path)} if audit_path and os.path.exists(audit_path) else {}
    scenes = scene_table()
    proven_of = {gensets.gen_name(p): p for p, sc, t in gensets.proven_index()}
    pos4b, launches4b = parse_m4b()
    results = parse_results(open(handover_path).read()) if handover_path and os.path.exists(handover_path) else {}
    sz_order = sz_rows()
    m3e_order = [n for n in patch_rows(os.path.join(SETS_ROOT, 'm3e', 'sets.patch')) if n in ('gen_clrLS', 'gen_clrCD', 'gen_clrdrLS', 'gen_fbfetch')]
    ck = Checker()
    cur = []
    for d, n, p in files:
        if (d, n) in sup:
            continue
        bd, cn = d, n                                       # batch / name the m4 / m4b logic keys on (an m5a combination `_r2` is keyed like the original)
        if d in ('m5a', 'm5b', 'm5c', 'm5d') and n.startswith(('gen_c_', 'gen_c2_')):
            bd, cn = ('m4b' if n.startswith('gen_c2_') else 'm4'), re.sub(r'_r\d+$', '', n)
        r = dict(name=n, dir=d, path=p, old=n, new_of='', bd=bd, cn=cn)
        if d == 'fix1' or (d == 'm3f'):
            r['old'] = (m3f_new.get(n) or {}).get('old') or n[:-3]
        a = audit.get(r['old'], {})
        r['audit'] = a
        scene = scenes.get(r['old'], ('', ''))[0] or a.get('source_scene', '')
        if d == 'sz' or (d == 'm5a' and n.startswith('gen_sz_')):
            scene, kind = 'r2_t0', 'size ladder'
        elif bd in ('m4', 'm4b'):
            scene, kind = cn.split('_', 2)[2], 'combination'
        elif n in M2_ROWS and n not in ('gen_t0', 'gen_rtri'):
            kind = 'variant'
            scene = {'gen_rtri_dev': 'r_tri'}.get(n, 'r2_t0')
        elif n == 'gen_t0':
            kind, scene = 'capture counterpart', 'r2_t0'
        else:
            kind = 'capture counterpart'
            if n == 'gen_rtri':
                scene = 'r_tri'
        r['kind'], r['scene'] = kind, scene
        pr = proven_of.get(r['old'], '') if kind == 'capture counterpart' else ''
        r['proven'] = pr
        # class
        cls = ''
        if kind == 'combination' and bd == 'm4b':
            cls = 'joined' if ':' in launches4b.get(cn, '') else 'own capture'
        else:
            ac = a.get('donor_class', '')
            if n in m3f_new:
                cls = {'independent': 'independent donor', 'own capture': 'own capture'}.get(m3f_new[n]['cls'], m3f_new[n]['cls'])
            elif ac and '(no proven set' not in ac and not ac.startswith('independent-fails'):
                cls = 'independent donor' if ac.startswith('independent') else 'own capture'
            elif d == 'm3e':
                cls = 'own capture'
            else:
                cls = ck.donor_class(scene) or 'own capture'
        r['cls'] = cls
        # same VAs, comparison
        if not pr:
            r['same_vas'], r['wrong'], r['omitted'], r['cmp_src'] = 'n-a', 'NOT COMPARED', 'NOT COMPARED', ('no proven counterpart set (%s)' % kind)
        else:
            if n in m3f_new:
                r['same_vas'] = m3f_new[n]['same_vas']
                w, o = [x.strip() for x in m3f_new[n]['wo'].split('/')]
                r['wrong'], r['omitted'], r['cmp_src'] = w, o, 'm3f handover (cmpset full comparison)'
            elif r['old'] in m3f_same:
                r['same_vas'] = m3f_same[r['old']]
                r['wrong'], r['omitted'], r['cmp_src'] = '0', '0', 'm3f handover (unchanged file re-compared)'
            else:
                r['same_vas'] = a.get('same_pool_vas_as_proven', 'n-a')
                r['wrong'], r['omitted'], r['cmp_src'] = a.get('wrong', '') or 'NOT COMPARED', a.get('omitted', '') or 'NOT COMPARED', 'fix1 audit (inventory/sets-audit.tsv)'
                if not a.get('wrong'):
                    r['cmp_src'] = 'NOT COMPARED: ' + a.get('compared', 'no audit row')
        r['placement'] = bool(a.get('placement')) or 'placement only' in (m3f_new.get(n) or {}).get('note', '')
        # verdict style
        has = lambda e: os.path.exists(r['path'][:-4] + '.' + e)
        if d == 'sz' or (d == 'm5a' and n.startswith('gen_sz_')) or n == 'gen_t0_cc2':
            r['style'] = 'legend counts'
        elif bd in ('m4', 'm4b') and has('rgba') and has('mask'):
            r['style'] = 'pixels by .rgba+.mask'
        elif bd in ('m4', 'm4b') and has('depth.bin') and has('depth.mask'):          # a depth-only set: no .rgba, the picture is the depth image (m5c; a byte compare can never pass, the GPU writes compressed records)
            r['style'] = 'pixels by .depth.bin+.depth.mask'
        else:
            r['style'] = 'bytes'
        r['hw'] = results.get(n, 'not run')
        why, nd, note = ck.check(p, cn, scene, pr, bd)
        r['dangling'], r['dnote'] = nd, note
        r['why'] = why
        if n in GEO:
            r['why'] = r['why'] + ['proven counterpart fails on hardware (gpudb #1765, gate 21): run only next to a fresh run of the proven set in the same boot']
        r['status'] = 'hold' if r['why'] else 'ok'
        if progress:
            progress(r)
        cur.append(r)
    order(cur, audit, m3f_new, sz_order, m3e_order, pos4b)
    sup_rows = [dict(old=n, dir=d, replaced_by=v[0], reason=v[1]) for (d, n), v in sorted(sup.items(), key=lambda kv: (BATCHES.index(kv[0][0].split('/')[0]), kv[0][1]))]
    return cur, sup_rows


def _grp(r):
    n = r['old']
    if r['status'] == 'hold':
        return 9
    if r['dir'] == 'm3e':
        return 4
    if r['placement']:
        return 7
    if n in MSAA:
        return 6
    if r['same_vas'] == 'no':
        return 5
    return 2 if r['cls'] == 'independent donor' else 3


def order(cur, audit, m3f_new, sz_order, m3e_order, pos4b):
    """run_order (1..n over every row) and run_class; the fixed hardware ids of m2 / sz are not run-order positions"""
    byname = {r['name']: r for r in cur}

    def oid(r):
        a = audit.get(r['old'], {})
        try:
            return int(a.get('run_order') or 10 ** 6)
        except ValueError:
            return 10 ** 6
    seq = [n for n in M2_RUN if n in byname]
    seq += [n for n in sz_order if n in byname]
    seq += [r['name'] for r in cur if r['dir'] == 'm5a' and r['kind'] == 'size ladder' and r['name'] not in seq]     # corrected size-ladder sets run where the old one ran
    for r in cur:
        r['grp'] = 0
    for n in seq:
        byname[n]['grp'] = 1
    rest = [r for r in cur if r['name'] not in seq and r['kind'] not in ('combination',) and r['name'] not in M2_BISECT]
    glob_order = {n: i for i, n in enumerate(m3e_order)}
    rest.sort(key=lambda r: (_grp(r), glob_order.get(r['name'], 0), oid(r), r['old']))
    for r in rest:
        r['grp'] = _grp(r)
    # held rows go last, after the bisect sets
    ok_rest = [r for r in rest if r['grp'] != 9]
    held = [r for r in rest if r['grp'] == 9]
    seq += [r['name'] for r in ok_rest]
    seq += [n for n in M2_BISECT if n in byname and byname[n]['status'] == 'ok']
    for n in M2_BISECT:
        if n in byname:
            byname[n]['grp'] = 10 if byname[n]['status'] == 'ok' else 9
    # combinations after the nearest set
    try:
        M4M, M4BM = _mod('m4.make'), _mod('m4b.make')
        near = {}
        for r in cur:
            if r['kind'] == 'combination':
                if r['bd'] == 'm4':
                    c = M4M.COMBOS[r['scene']]
                    near[r['name']] = c.nearest or c.base
                else:
                    near[r['name']] = M4BM.SPECS[r['scene']].nearest
    except Exception:
        near = {}
    set_of = {}
    for r in cur:
        if r['kind'] == 'capture counterpart' and r['scene']:
            if r['scene'] not in set_of or r['name'].endswith('_r2') or r['dir'] == 'm3e':
                set_of[r['scene']] = r['name']
    combos = [r for r in cur if r['kind'] == 'combination' and r['status'] == 'ok']

    def fp(r):
        a = audit.get(r['cn'], {})
        return (r['bd'] != 'm4' or a.get('m4_footprint') != 'captured pairs only', r['bd'] == 'm4b', pos4b.get(r['cn'], 0), r['name'])
    tail = []
    for r in sorted(combos, key=fp):
        anchor = set_of.get(near.get(r['name']))
        if anchor in seq:
            i = seq.index(anchor) + 1
            while i < len(seq) and byname[seq[i]]['kind'] == 'combination':
                i += 1
            seq.insert(i, r['name'])
        else:
            tail.append(r['name'])
        r['grp'] = 8
    # tail combos before the bisect sets
    j = len(seq)
    while j > 0 and seq[j - 1] in M2_BISECT:
        j -= 1
    seq[j:j] = tail
    seq += [r['name'] for r in held]
    for r in cur:
        if r['kind'] == 'combination' and r['status'] == 'hold':
            r['grp'] = 9
            if r['name'] not in seq:
                seq.append(r['name'])
    assert sorted(seq) == sorted(byname), (set(byname) ^ set(seq), [n for n, k in collections.Counter(seq).items() if k > 1])
    for i, n in enumerate(seq):
        byname[n]['run_order'] = i + 1
    return seq


def read_pinned(path):
    """{name: id} of an earlier index (the ids the hardware run runs now), {} when there is none.  The slots come from the sets.patch next to it (a row of a superseded set keeps its slot, so the
    ids of the index alone have gaps); every id of index.tsv must equal the row position in that patch"""
    if not path or not os.path.exists(path):
        return {}
    idx = {r['name']: int(r['id']) for r in read_tsv(path)}
    pp = os.path.join(os.path.dirname(path), 'sets.patch')
    if not os.path.exists(pp):
        return idx
    rows = patch_rows(pp)                      # the first row re-adds gen_t0_cc2 (id 145)
    pinned = {n: 145 + i for i, n in enumerate(rows)}
    for n, i in idx.items():
        assert pinned.get(n, i) == i, ('index.tsv and sets.patch disagree', n, i, pinned.get(n))      # the patch lists only the last base row and the appended rows
        pinned.setdefault(n, i)
    return pinned


def assign_ids(cur, base_text, sz_patch_rows, pinned=None):
    """ids = row positions of the table: the m2 rows at 139..145 and the sz rows at 146..164 stay where the hardware branch / sz patch put them, then every other current set in run order.
    pinned = {name: id} of an earlier index: every row of that index keeps its position (also a set that is no longer current: its row stays, so no later id moves), and the sets that are new are
    appended after the highest pinned id in run order.  An sz row whose set is superseded (m5a) keeps its row and has no id in the index"""
    rows = s1_rows(base_text)
    assert rows[-len(M2_ROWS):] == list(M2_ROWS), 'the base table does not end with the m2 rows'
    first = FIRST_SETS1_ID + len(rows) - len(M2_ROWS)
    assert first == 139, first
    table = list(rows) + list(sz_patch_rows)
    have = set(table)
    byname = {r['name']: r for r in cur}
    if not pinned:
        missing = [n for n in sz_patch_rows if n not in byname]
        assert not missing, 'sz rows without a current set: %s' % missing
    else:
        start = FIRST_SETS1_ID + len(table)
        old = sorted(((i, n) for n, i in pinned.items() if i >= start))
        assert [i for i, n in old] == list(range(start, start + len(old))), 'the pinned ids are not contiguous after the sz rows'
        for n, i in pinned.items():
            if i < start and n in have:
                assert FIRST_SETS1_ID + table.index(n) == i, (n, i)
        table += [n for i, n in old]
        have.update(n for i, n in old)
    rest = sorted((r for r in cur if r['name'] not in have), key=lambda r: r['run_order'])
    table += [r['name'] for r in rest]
    ids = {}
    for i, n in enumerate(table):
        if n in byname:
            ids[n] = FIRST_SETS1_ID + i
    if pinned:
        for n, i in pinned.items():
            if n in ids:
                assert ids[n] == i, ('id moved', n, i, ids[n])
    return table, ids


def make_patch(base_text, table):
    """unified diff of the base file against the file with the S1() rows of `table` (base rows kept, the last base row loses its ';')"""
    old = base_text.split('\n')
    if old and old[-1] == '':
        old.pop()                  # a final newline is not a line of the diff
    last = max(i for i, l in enumerate(old) if re.match(r'^\s*S1\("[^"]*"\);\s*$', l))
    base_rows = s1_rows(base_text)
    new_names = table[len(base_rows):]
    assert table[:len(base_rows)] == base_rows
    m = re.match(r'^(\s*)S1\("([^"]*)"\);\s*$', old[last])
    ind = m.group(1)
    new = old[:last] + [ind + 'S1("%s")' % m.group(2)] + [ind + 'S1("%s")' % n for n in new_names[:-1]] + ([ind + 'S1("%s");' % new_names[-1]] if new_names else []) + old[last + 1:]
    if not new_names:
        new = old
    diff = difflib.unified_diff(old, new, 'a/' + TABLE_FILE, 'b/' + TABLE_FILE, lineterm='', n=3)
    head = ['# sets.patch (agxgen setindex): ONE patch against %s of a development stream at %s; ids = 9 + row position; m2 rows 139..145 kept, sz rows 146..164 as ./scratch/agxgen/sz/sets.patch,' % (TABLE_FILE, BASE_COMMIT),
            '# then every other current set in recommended run order (held sets last); identify by NAME; see README.md and index.tsv']
    return '\n'.join(head + list(diff)) + '\n'


def apply_rows(base_text, table):
    """the table text after the patch (used by the tests and by the self-check): base file with the new rows"""
    old = base_text.split('\n')
    last = max(i for i, l in enumerate(old) if re.match(r'^\s*S1\("[^"]*"\);\s*$', l))
    base_rows = s1_rows(base_text)
    m = re.match(r'^(\s*)S1\("([^"]*)"\);\s*$', old[last])
    names = table[len(base_rows):]
    new = old[:last] + [m.group(1) + 'S1("%s")' % m.group(2)] + [m.group(1) + 'S1("%s")' % n for n in names[:-1]] + [m.group(1) + 'S1("%s");' % names[-1]] + old[last + 1:]
    return '\n'.join(new)


# ---------------------------------------------------------------- writers
INDEX_COLS = ['name', 'directory', 'id', 'kind', 'proven_counterpart', 'class', 'same_pool_vas_as_proven', 'wrong_bytes', 'omitted_bytes', 'comparison_source', 'dangling_pointers',
              'verdict_style', 'status', 'hold_reason', 'run_order', 'run_class', 'hardware_verdict']


def write_index(cur, ids, out):
    with open(os.path.join(out, 'index.tsv'), 'w') as f:
        f.write('\t'.join(INDEX_COLS) + '\n')
        for r in sorted(cur, key=lambda r: ids[r['name']]):
            f.write('\t'.join(str(x) for x in (r['name'], r['dir'], ids[r['name']], r['kind'], r['proven'], r['cls'], r['same_vas'], r['wrong'], r['omitted'], r['cmp_src'], r['dangling'], r['style'], r['status'],
                                              '; '.join(r['why']), r['run_order'], r['grp'], r['hw'])) + '\n')


def write_superseded(sup, out):
    with open(os.path.join(out, 'superseded.tsv'), 'w') as f:
        f.write('old\tdirectory\treplaced_by\treason\n')
        for s in sup:
            f.write('%s\t%s\t%s\t%s\n' % (s['old'], s['dir'], s['replaced_by'], s['reason']))


def write_links(cur, out):
    d = os.path.join(out, 'sets')
    os.makedirs(d, exist_ok=True)
    for x in os.listdir(d):
        if os.path.islink(os.path.join(d, x)):
            os.unlink(os.path.join(d, x))
    n = 0
    for r in cur:
        src = os.path.dirname(r['path'])
        for fn in sorted(os.listdir(src)):
            if fn.startswith(r['name'] + '.'):
                os.symlink(os.path.join(src, fn), os.path.join(d, fn))
                n += 1
    return n


def counts(cur):
    return dict(kind=collections.Counter(r['kind'] for r in cur), cls=collections.Counter(r['cls'] for r in cur), status=collections.Counter(r['status'] for r in cur),
                run_class=collections.Counter(r['grp'] for r in cur))


def write_readme(cur, sup, ids, table, out, nlinks):
    c = counts(cur)
    held = [r for r in cur if r['status'] == 'hold']
    ok_ids = sorted(ids[r['name']] for r in cur)
    L = []
    L.append('# agxgen: one current set index and one set-table patch\n')
    L.append('Made by `python3 -m tools.agxgen.setindex --out ./scratch/agxgen/all/` from the files on disk. Nothing in the batch directories was rebuilt, rewritten, moved or deleted.\n')
    L.append('Files: `index.tsv` (one row per CURRENT set), `superseded.tsv` (files that must not be run, with the file that replaces them), `sets.patch` (the set table, ONE patch), `sets/` (%d symlinks, '
             '`<name>.<ext>` -> the file in its batch directory; current names are unique, so one flat directory can be staged).\n' % nlinks)
    L.append('## How the ids were assigned\n')
    L.append('Ids are row positions in `sets1[]` of `%s` (id = 9 + row index: 5 container names and 3 merged triangle sets come first). The base is a development stream at %s.\n' % (TABLE_FILE, BASE_COMMIT))
    L.append('* 139..145: the m2 rows as the hardware branch has them (gen_t0, gen_rtri, gen_t0_cc, gen_t0_vp, gen_t0_dev, gen_rtri_dev, gen_t0_cc2); the hardware verdicts of the RESULTS sections belong to these ids.')
    L.append('* 146..164: the 19 size-ladder rows, exactly as `./scratch/agxgen/sz/sets.patch` gives them. A row whose set is superseded (superseded.tsv, batch m5a: gen_sz_256x256_tl64) keeps its slot and has no line in index.tsv; do not stage it.')
    L.append('* %d..%d: every other current set in recommended run order (column `run_order`), the held sets last. The old per-batch "expected ids" (m3a .. m4b, the 139..274 plan of m3d/sets-all.patch, fix1 275/276, m3e 277..280, m3f 281..303, m4b 304..325) are void; identify by NAME.' %
             (165, max(ids.values())))
    L.append('* Ids are PINNED to the earlier index (`--pin`, default this directory\'s own index.tsv): every id of an earlier run stays, and a set that is new (batch m5a) is appended after the highest id in run order; '
             'so `run_order` is monotonic only within the sets of one run.')
    L.append('* `index.tsv` is sorted by id. `run_order` is the position in the recommended run order over ALL rows; because 139..164 are fixed by the hardware branch, ids 139..164 are not in run order '
             '(e.g. gen_t0_dev = 143 is a bisect set and runs near the end; gen_sz_* run right after the five m2 control sets).')
    L.append('* The patch changes only the tail of the table (the last base row loses its `;`, rows are appended); the table is a packed string `S1("name") ...;`. Name rule respected by every row: `gen_[A-Za-z0-9_]+`, at most %d characters '
             '(the longest name of an existing patch). `git apply --check` was run on a scratch copy of the base file.\n' % MAX_NAME)
    L.append('## Counts\n')
    L.append('Current sets: %d (ok %d, hold %d); superseded files: %d (not in the patch).\n' % (len(cur), c['status']['ok'], c['status']['hold'], len(sup)))
    L.append('| kind | sets |\n|---|---|')
    for k in KINDS:
        L.append('| %s | %d |' % (k, c['kind'].get(k, 0)))
    L.append('\n| class | sets |\n|---|---|')
    for k, v in sorted(c['cls'].items()):
        L.append('| %s | %d |' % (k, v))
    L.append('\nClass = where the items of the set come from: `independent donor` = the scene\'s items also come from another scene (the scoreboard\'s independent run passes); `own capture` = no other scene has the item keys; '
             '`joined` = a combination with a pipeline launch joined from another capture (m4b c01, h01..h04, h06..h08). Counterparts and combinations take the class of the fix-pass-1 audit / the m3f table; '
             'size-ladder and m2 variants take the class of their donor scene (r2_t0 / r_tri) from the scoreboard run done by this tool.\n')
    L.append('## Run order classes (`run_class` in index.tsv)\n')
    L.append('| class | meaning | sets |\n|---|---|---|')
    for k in sorted(CLASS_TEXT):
        L.append('| %d | %s | %d |' % (k, CLASS_TEXT[k], c['run_class'].get(k, 0)))
    L.append('\nOrder: class 1 = the five m2 control sets (gen_rtri, gen_t0, gen_t0_vp, gen_t0_cc, gen_t0_cc2: all have run), then the 19 gen_sz_* sets in the order of the sz hand-over; class 2, 3, the four m3e sets (after the m3 sets of class 1..3 '
             'as the m3e hand-over asks), class 5, 6 (MSAA), 7 (placement-only); the m4 / m4b combinations are inserted after the set of their nearest captured scene (a combination runs only after its nearest m3 set; m4 sets '
             'resting on captured one-property pairs first); the two m2 *_dev bisect sets (143, 144) after all others; held sets last. Within a class the order of the fix-pass-1 audit (`run_order`) is kept; the `_r2` sets take their '
             'predecessor\'s place and the class of their new pool VAs (same VAs yes / subset count as proven VAs).\n')
    L.append('## Held and why\n')
    if held:
        L.append('| set | id | reason |\n|---|---|---|')
        for r in sorted(held, key=lambda r: ids[r['name']]):
            L.append('| %s | %d | %s |' % (r['name'], ids[r['name']], '; '.join(r['why'])))
    else:
        L.append('none')
    L.append('\nA hold means: do not run now. The row stays in the table so ids stay stable. Held rows are at the end of the table.\n')
    L.append('## Superseded (not in the patch)\n')
    L.append('`superseded.tsv`: %d files: the old files that have an `_r2` in fix1 (gen_2draw, gen_fbclossy) or m3f (23 sets, gen_ms4dep among them), and the held/ copies of m3b and m3e (earlier builds). '
             'Hand-over corrections 1 (gen_2draw broken) and the m3f "use the `_r2` file instead of the old one" are applied; the old files are still on disk and were not touched.\n' % len(sup))
    L.append('## How a row was checked\n')
    L.append('Every current set was re-read from its files: strict container read, `to_bytes()` equal to the file, `.crc` equal to crc32 of the file, `.exp` present, no dangling pointer by the set\'s own relocation graph '
             '(`reach.container_dangling`, with the proven set\'s own dangling pointers and the sub-range render-target ranges the monitor writes subtracted, as audit.py does). The comparison columns (wrong / omitted bytes against '
             'the proven container) are NOT recomputed here: they are taken from the m3f hand-over (101 counterpart sets re-compared there), else from the fix-pass-1 audit; `comparison_source` names the source; '
             'sets without a proven counterpart (variants, combinations, size ladder) are `NOT COMPARED`. Hardware verdicts are parsed from the RESULTS sections of HANDOVER-FOR-HW.md.\n')
    open(os.path.join(out, 'README.md'), 'w').write('\n'.join(L) + '\n')


def self_check(base_text, table, patch_text, cur, ids):
    """git apply --check on a scratch copy of the base file; the patched table has the names of the index at id = row position.  Raises AssertionError"""
    import tempfile
    scratch = os.environ.get('AGXGEN_SCRATCH', './scratch/agxgen-idx-scratch')
    os.makedirs(scratch, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as t:
        f = os.path.join(t, 'openboot/src/agx_rplfile.c')
        os.makedirs(os.path.dirname(f))
        open(f, 'w').write(base_text)
        pp = os.path.join(t, 'sets.patch')
        open(pp, 'w').write(patch_text)
        r = subprocess.run(['git', 'apply', '--check', '-p1', pp], cwd=t, capture_output=True, text=True)
        assert r.returncode == 0, 'git apply --check failed: ' + r.stderr
        subprocess.run(['git', 'apply', '-p1', pp], cwd=t, check=True)
        got = open(f).read()
    assert got == apply_rows(base_text, table), 'patched file differs from the expected table text'
    rows = s1_rows(got)
    pos = {n: FIRST_SETS1_ID + i for i, n in enumerate(rows)}
    for n, i in ids.items():
        assert pos[n] == i, (n, pos[n], i)
    assert set(rows) >= set(ids) and len(rows) == len(set(rows))
    return len(rows)


def run(out, audit_path=DEFAULT_AUDIT, handover_path=DEFAULT_HANDOVER, base_path=None, quiet=False, pin_path=None):
    os.makedirs(out, exist_ok=True)
    prog = None if quiet else (lambda r: sys.stderr.write('%-44s %-9s %s\n' % (r['name'], r['dir'], r['status'] + ' ' + '; '.join(r['why'])[:90])))
    cur, sup = build_rows(audit_path, handover_path, prog)
    base_text = base_c(base_path)
    table, ids = assign_ids(cur, base_text, sz_rows(), read_pinned(pin_path))
    for n in table[len(s1_rows(base_text)):]:
        assert NAME_RE.match(n) and len(n) <= MAX_NAME, n
    patch = make_patch(base_text, table)
    n_rows = self_check(base_text, table, patch, cur, ids)
    for r in cur:
        r['id'] = ids[r['name']]
    write_index(cur, ids, out)
    write_superseded(sup, out)
    open(os.path.join(out, 'sets.patch'), 'w').write(patch)
    nl = write_links(cur, out)
    write_readme(cur, sup, ids, table, out, nl)
    return cur, sup, ids, table, n_rows


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--audit', default=DEFAULT_AUDIT)
    ap.add_argument('--handover', default=DEFAULT_HANDOVER)
    ap.add_argument('--pin', default=DEFAULT_PIN, help='an earlier index.tsv whose ids stay (default: %s if it exists); "" = assign every id afresh' % DEFAULT_PIN)
    ap.add_argument('--base-c', help='a copy of %s at %s (default: git show from %s)' % (TABLE_FILE, BASE_COMMIT, GPUGEN_WORKTREE))
    a = ap.parse_args(argv)
    cur, sup, ids, table, n = run(a.out, a.audit, a.handover, a.base_c, pin_path=a.pin)
    c = counts(cur)
    print('current %d (ok %d, hold %d), superseded %d, table rows %d, ids %d..%d' % (len(cur), c['status']['ok'], c['status']['hold'], len(sup), n, min(ids.values()), max(ids.values())))
    for r in cur:
        if r['status'] == 'hold':
            print('  hold %-40s %s' % (r['name'], '; '.join(r['why'])[:200]))
    return 0


if __name__ == '__main__':
    sys.exit(main())

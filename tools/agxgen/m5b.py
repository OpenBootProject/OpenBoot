#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen batch m5b: the eight m4 sets whose files on disk were not what the code builds (found by drift.py), rebuilt as NEW files with the suffix `_r2`.

    python3 -m tools.agxgen.m5b --out ./scratch/agxgen/m5b [--index ./scratch/agxgen/all/index.tsv]

Cause (m5b-report.md): the m4 files were written at ff6e1635; fix pass 1 then changed the pool VA rule (hardware fact, commit 7811c5fb) and M3f the pipeline-heap size of MSAA passes and the order of the
two private multisample surfaces of the 4x depth pass (commit 8b93d0a0).  Both are deliberate corrections that the captured corpus supports (rule census in the report); the m4 files were never rewritten.
The new files differ from the old ones ONLY at address sites (same pool + offset, other VA) and in the mapped pool layout; every sidecar (.exp .rgba .mask .depth.*) is byte-identical.

Writes per set .rpl .crc .exp .txt .json .rgba .mask (+ .depth.* where the batch writes them) and handover.md.  The old files in m4/ are never touched.
"""
import argparse
import collections
import os
import sys

try:
    from . import container as C, pack, userblock
    from .m4 import checks as M4C, run as M4RUN
    from .m5b_sets import CORRECTED
except ImportError:
    import container as C
    import pack
    import userblock
    from m4 import checks as M4C, run as M4RUN
    from m5b_sets import CORRECTED

OUT = './scratch/agxgen/m5b'
OLD = './scratch/agxgen/m4'


def annotate(old_rpl, base):
    """what differs between the file on disk (old_rpl) and today's build of the m4 combination `base`: dict(new bytes, payload diff, fields {(pool, field, target): n}, unexplained [..], moved segments,
    sites that name another pool / offset)"""
    d, built = M4C.build_combo(base)
    pk = pack.make_container(built, 'x')
    new, old = pk.container, C.Container.read(old_rpl)
    sites = pk.pools.sites
    roles = pk.segroles

    def site_at(where, off):
        best = None
        for s in sites:
            if s.where == where and s.offset <= off < s.offset + 16 and (best is None or s.offset > best.offset):
                best = s
        return best
    fields = collections.Counter()
    unexplained, total = [], 0
    for k in range(len(new.rec)):
        if old.rec[k] != new.rec[k]:
            total += 1
            s = site_at('command', k + userblock.HDR_SIZE)
            fields[('user block', s.field if s else '?', '%s+%#x' % (s.sym.role, s.sym.offset) if s and s.sym else '?')] += 1
            if s is None or s.sym is None:
                unexplained.append(('user block', k))
    for i, (sa, sb) in enumerate(zip(old.segments, new.segments)):
        for k in range(min(len(sa.body), len(sb.body))):
            if sa.body[k] != sb.body[k]:
                total += 1
                off = sa.data_start + k
                s = site_at(roles[i], off)
                fields[(roles[i], s.field if s else '?', '%s+%#x' % (s.sym.role, s.sym.offset) if s and s.sym else '?')] += 1
                if s is None or s.sym is None:
                    unexplained.append((roles[i], off))
    moved = [(roles[i], sa.gpu, sa.size, sb.gpu, sb.size) for i, (sa, sb) in enumerate(zip(old.segments, new.segments)) if (sa.gpu, sa.size) != (sb.gpu, sb.size)]
    other = 0
    for xa, xb in zip(old.relocs, new.relocs):
        ia, ib = old.seg_of(xa.target), new.seg_of(xb.target)
        if (xa.seg, xa.off, xa.kind, ia) != (xb.seg, xb.off, xb.kind, ib) or xa.target - old.segments[ia].gpu != xb.target - new.segments[ib].gpu:
            other += 1
    return dict(total=total, fields=fields, unexplained=unexplained, moved=moved, other_target=other, n_segments=(len(old.segments), len(new.segments)), n_relocs=(len(old.relocs), len(new.relocs)),
                sizes=(len(open(old_rpl, 'rb').read()), len(new.to_bytes())), same_layout=len(old.segments) == len(new.segments) and len(old.relocs) == len(new.relocs), built=built)


def write_all(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    rows = collections.OrderedDict()
    for old, new, base, why in CORRECTED:
        note = 'm5b correction of %s: %s' % (old, why)
        row = M4RUN.write_combo(base, out_dir, suffix='_r2', note=note)
        built = M4C.build_combo(base)[1]
        dang, sh_ok, sh_diff, pk = _fix1(built, new, row['nearest'])
        ann = annotate(os.path.join(OLD, old + '.rpl'), base)
        side = {}
        names = {f[len(old) + 1:] for f in os.listdir(OLD) if f.startswith(old + '.')} | {f[len(new) + 1:] for f in os.listdir(out_dir) if f.startswith(new + '.')}
        for e in sorted(names - {'rpl', 'crc', 'txt', 'json'}):
            a, b = os.path.join(OLD, old + '.' + e), os.path.join(out_dir, new + '.' + e)
            side[e] = os.path.exists(a) and os.path.exists(b) and open(a, 'rb').read() == open(b, 'rb').read()
        row.update(dangling=dang, shifted_ok=sh_ok, ann=ann, sidecars=side)
        if dang or not sh_ok or ann['unexplained'] or row['check_a']['unexplained'] or not all(side.values()):
            raise SystemExit('%s: checks failed: dangling %s shifted %s unexplained %s footprint %s sidecars %s' % (new, dang[:2], sh_ok, ann['unexplained'][:3], row['check_a']['unexplained'][:3], side))
        rows[new] = row
        sys.stderr.write('%-42s bytes %3d dangling %d shifted %s footprint-unexplained %d sidecars identical %s\n' % (new, ann['total'], len(dang), sh_ok, len(row['check_a']['unexplained']), all(side.values())))
    return rows


def _fix1(built, name, nearest):
    try:
        from .m4b import checks as M4BC
    except ImportError:
        from m4b import checks as M4BC
    return M4BC.fix1_checks(built, name, nearest)


def read_ids(path):
    ids = {}
    if path and os.path.exists(path):
        with open(path) as f:
            head = f.readline().rstrip('\n').split('\t')
            for line in f:
                p = line.rstrip('\n').split('\t')
                ids[p[0]] = p[head.index('id')]
    return ids


def old_id(name, index=OUT + '/../all/index.tsv'):
    """id of a handed-over set: its row position in the set table of ./scratch/agxgen/all/sets.patch"""
    try:
        from . import setindex
    except ImportError:
        import setindex
    rows = setindex.patch_rows(os.path.join(setindex.SETS_ROOT, 'all', 'sets.patch'))
    return 145 + rows.index(name)


def handover_text(rows, ids):
    L = ['# agxgen batch m5b: eight m4 sets rebuilt because the files on disk were not what the code builds\n',
         'New directory; nothing in m4/ or any earlier batch directory was modified. The old file of every row below is superseded (`./scratch/agxgen/all/superseded.tsv`): do not run it. None of the eight old sets had a '
         'hardware verdict (all "not run" in the index). Ids are PINNED: 139..322 are unchanged, the eight new sets are appended after 322 in the order of their old sets\' run order; each old set keeps its row in the '
         'set table (a slot without a file: do not stage it).\n',
         'Cause, evidence and what the hardware run does differently: m5b-report.md. In one line: the m4 files were written at agxgen ff6e1635; two later deliberate corrections (pool VA rule of hardware fact, '
         'MSAA pipeline heap size and multisample surface order of commit 8b93d0a0) change the VAs of the pools behind a render target of 0xc000 / 0x14000 bytes or behind an MSAA heap, and the files were never rewritten.\n',
         '## The sets (old file -> new file)\n',
         '| new set | id | replaces (old id) | what changed | payload bytes differing (user block + pool bodies) | address sites naming another pool / offset | differing fields (pointer words) |',
         '|---|---|---|---|---|---|---|']
    for new, r in rows.items():
        old = [o for o, n, b, w in CORRECTED if n == new][0]
        a = r['ann']
        L.append('| %s | %s | %s (%d) | %s | %d | %d of %d | %d distinct fields, 0 not at a pointer site |' % (
            new, ids.get(new, 'after 322 (see index.tsv)'), old, old_id(old), [w for o, n, b, w in CORRECTED if n == new][0].split('. Only')[0][:230] + ' ...', a['total'], a['other_target'], a['n_relocs'][1], len(a['fields'])))
    L.append('')
    for new, r in rows.items():
        a = r['ann']
        old = [o for o, n, b, w in CORRECTED if n == new][0]
        L += ['## %s (replaces %s)\n' % (new, old),
              '* Reason: %s.' % [w for o, n, b, w in CORRECTED if n == new][0],
              '* Container: segments %d -> %d, relocation sites %d -> %d, file size %d -> %d bytes. Pools whose VA or size changed:' % (a['n_segments'][0], a['n_segments'][1], a['n_relocs'][0], a['n_relocs'][1], a['sizes'][0], a['sizes'][1]),
              '  ' + ', '.join('%s %#x/%#x -> %#x/%#x' % m for m in a['moved'][:8]) + (' ... (%d pools)' % len(a['moved']) if len(a['moved']) > 8 else ''),
              '* Payload bytes differing: %d, every one inside an address site (checked against the builder\'s own site list: 0 outside). By pool and field:' % a['total']]
        for (pool, field, tgt), n in sorted(a['fields'].items(), key=lambda t: (-t[1], t[0])):
            L.append('  * %d byte(s): %s, field `%s`, points to %s' % (n, pool, field, tgt))
        L += ['* Sidecars (.exp .rgba .mask .depth.*): byte-identical to the old set\'s: %s.' % ', '.join(sorted(r['sidecars'])),
              '* Checks on the new file: dangling pointers %d, shifted round trip %s, footprint check (a) with %d unexplained fields, overlap check (finish_regions: the build completed), non-pointer bytes identical to the old file '
              '(donor blobs unchanged), expected image and verdict rules unchanged (see the m4 hand-over for what the combination tests).' % (len(r['dangling']), 'ok' if r['shifted_ok'] else 'FAILED', len(r['check_a']['unexplained'])),
              '']
    L += ['## Not verified', '* No hardware run. Whether the old VA layout would also have passed is not known (the monitor moves each pool class by one constant, so relative distances are what matter); the new layout is the one the '
          'captures have (236 of 243 scenes), the old one is not.', '']
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--index', default='./scratch/agxgen/all/index.tsv')
    a = ap.parse_args(argv)
    if os.path.abspath(a.out).rstrip('/') in (OLD, './scratch/agxgen/all', './scratch/agxgen/m5a'):
        raise SystemExit('refusing to write into an existing batch directory')
    rows = write_all(a.out)
    with open(os.path.join(a.out, 'handover.md'), 'w') as f:
        f.write(handover_text(rows, read_ids(a.index)))
    print('%d sets written to %s' % (len(rows), a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())

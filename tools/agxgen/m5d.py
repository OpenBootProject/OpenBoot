#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen batch m5d: sets rebuilt after the a14 hardware contradiction (a14-report.md): the index-list trailer of an INDIRECT indexed draw.

    python3 -m tools.agxgen.m5d --out ./scratch/agxgen/m5d

Writes per set .rpl .crc .exp .txt .json .rgba .mask .pix (m4 combination writer + pixel.write_set_pix), README.md and handover.md.  Nothing in an earlier batch directory is touched.
Checks per set: the new .rpl differs from the old one ONLY in the trailer word of the index list (bytes listed in handover.md), the picture sidecars (.exp .rgba .mask) are byte-identical,
the footprint check (a) has 0 unexplained fields.
"""
import argparse
import os
import struct
import sys

try:
    from . import container as C, pixel as PX
    from .m4 import run as M4RUN
    from .m5d_sets import CORRECTED
except ImportError:
    import container as C
    import pixel as PX
    from m4 import run as M4RUN
    from m5d_sets import CORRECTED

OUT = './scratch/agxgen/m5d'
OLD = './scratch/agxgen/m4'


def rpl_diff(old_rpl, new_rpl):
    """[(segment index, gpu va of the byte's word, old word, new word)] over user block + segment bodies; raises when the layout differs"""
    a, b = C.Container.read(old_rpl), C.Container.read(new_rpl)
    if len(a.segments) != len(b.segments) or len(a.relocs) != len(b.relocs) or a.rec != b.rec:
        raise SystemExit('%s: container layout or user block differs' % new_rpl)
    out = []
    for i, (sa, sb) in enumerate(zip(a.segments, b.segments)):
        if (sa.gpu, sa.size, sa.data_start, len(sa.body)) != (sb.gpu, sb.size, sb.data_start, len(sb.body)):
            raise SystemExit('%s: segment %d moved' % (new_rpl, i))
        for k in range(0, len(sa.body) - 3, 4):
            wa, wb = struct.unpack_from('<I', sa.body, k)[0], struct.unpack_from('<I', sb.body, k)[0]
            if wa != wb:
                out.append((i, sa.gpu + sa.data_start + k, wa, wb))
    return out


def write_all(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    rows = []
    for old, new, base, why in CORRECTED:
        row = M4RUN.write_combo(base, out_dir, suffix='_r2', note='m5d correction of %s: %s' % (old, why))
        PX.write_set_pix(out_dir, new)
        words = rpl_diff(os.path.join(OLD, old + '.rpl'), os.path.join(out_dir, new + '.rpl'))
        side = {e: open(os.path.join(OLD, old + '.' + e), 'rb').read().replace(old.encode() + b' ', new.encode() + b' ', 1 if e == 'pix' else 0)
                == open(os.path.join(out_dir, new + '.' + e), 'rb').read() for e in ('exp', 'rgba', 'mask', 'pix')
                if os.path.exists(os.path.join(OLD, old + '.' + e))}          # .pix: equal but for the set name in its first line
        if row['check_a']['unexplained'] or not all(side.values()) or len(words) != 1:
            raise SystemExit('%s: checks failed: words %s footprint %s sidecars %s' % (new, words, row['check_a']['unexplained'], side))
        rows.append(dict(old=old, new=new, why=why, words=words, side=side, row=row))
    return rows


def read_ids(path):
    ids = {}
    if path and os.path.exists(path):
        with open(path) as f:
            head = f.readline().rstrip('\n').split('\t')
            for line in f:
                p = line.rstrip('\n').split('\t')
                ids[p[0]] = p[head.index('id')]
    return ids


def old_id(name):
    """id of a handed-over set: its row position in the set table of ./scratch/agxgen/all/sets.patch (a superseded set keeps its slot)"""
    try:
        from . import setindex
    except ImportError:
        import setindex
    rows = setindex.patch_rows(os.path.join(setindex.SETS_ROOT, 'all', 'sets.patch'))
    return '%d, now a slot without a file' % (145 + rows.index(name))


def handover_text(rows, ids):
    L = ['# agxgen batch m5d: indirect indexed draw, index-list trailer = index buffer bytes after the offset\n',
         'New directory; nothing in m4/ or any earlier batch directory was modified. The old file of every row below is superseded (`./scratch/agxgen/all/superseded.tsv`): its id stays a slot without a file '
         '(do not stage it). Ids are PINNED (setindex --pin: 0 ids moved); the new set is appended. Diagnosis and evidence: a14-report.md.\n',
         '| new set | id | replaces (old id) | .rpl words differing | sidecars identical | hardware prediction |', '|---|---|---|---|---|---|']
    for r in rows:
        L.append('| %s | %s | %s (%s) | %s | %s | trailer = extent reading: every exact pixel equal to %s.rgba (PASS); if the device instead took argument word 0 as an END index: the same first-triangle picture as the old set |' % (
            r['new'], ids.get(r['new'], '(see index.tsv)'), r['old'], ids.get(r['old'], old_id(r['old'])),
            '; '.join('segment %d word at %#x: %#010x -> %#010x' % w for w in r['words']), ', '.join(sorted(r['side'])), r['new']))
    L.append('')
    for r in rows:
        L += ['## %s (replaces %s)\n' % (r['new'], r['old']), '* Reason: %s.' % r['why'],
              '* Checks: footprint check (a) %d unexplained fields; container layout, user block and every other byte identical to the old .rpl; .exp .rgba .mask byte-identical, .pix equal but for the set name in its header (the picture is the '
              'description\'s, unchanged).' % len(r['row']['check_a']['unexplained']),
              '* Judge: `python3 -m tools.agxgen.pixel judge ./scratch/agxgen/all/sets <console.log>` (style pixels by .rgba+.mask, 64x64, rgba8: no format argument).', '']
    L += ['## Other handed-over sets with an indexed draw (same rule)', '',
          '* gen_c_a13_idx_first_base (226, direct, offset 4, count 6, 16-byte buffer): not affected: a direct draw keeps count x size = 12 bytes, which is also the buffer bytes after the offset (16 - 4) '
          'and exactly what the draw fetches from the offset address; its .rpl is unchanged by the fix.',
          '* gen_idx16 (209), gen_idx32 (217), gen_restart16 (223), gen_restart32 (224), gen_basevtx (225): capture counterparts (first index 0, offset 0, buffer = count x size): byte-identical to the captures before and after.',
          '* gen_indirect (246): non-indexed indirect draw: no index buffer, no trailer word: not affected.',
          '* No other current set has an indexed draw (scan of every description in ./scratch/agxgen/*/).', '',
          '## Not verified', '* No hardware run. The "OOB index" behaviour (read as 0, restart or truncation) is not known; it does not matter for the new set (every fetched index is inside the extent).', '']
    return '\n'.join(L)


README = ('# agxgen batch m5d\n\nOne set: `gen_c_a14_indirect_idx_first_base_inst_r2` replaces `gen_c_a14_indirect_idx_first_base_inst` (id 302, the only pixel FAIL of the regression run reg-2611211704).\n\n'
          'Why: the trailer word of the index list (index buffer size in words - 1, from the index buffer address) was the argument count x 2 = 12 bytes, but an indirect draw fetches indices '
          '[first_index, first_index + count) = [2, 8) from the buffer start: only one whole triangle lay inside, which is the picture the hardware gave. Now the buffer bytes after the offset (16). '
          'One stream word differs from the old .rpl; every picture sidecar is identical. See handover.md and a14-report.md.\n')


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--index', default='./scratch/agxgen/all/index.tsv')
    a = ap.parse_args(argv)
    if os.path.abspath(a.out).rstrip('/') in (OLD, './scratch/agxgen/all', './scratch/agxgen/m5a', './scratch/agxgen/m5b', './scratch/agxgen/m5c'):
        raise SystemExit('refusing to write into an existing batch directory')
    rows = write_all(a.out)
    with open(os.path.join(a.out, 'handover.md'), 'w') as f:
        f.write(handover_text(rows, read_ids(a.index)))
    with open(os.path.join(a.out, 'README.md'), 'w') as f:
        f.write(README)
    print('%d set(s) written to %s' % (len(rows), a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())

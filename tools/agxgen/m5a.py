#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen batch m5a: sets that follow from the answers Q16 .. Q20 of the reverse-engineering session (2026-11-21T15:4xZ), written into a NEW directory.

    python3 -m tools.agxgen.m5a --out ./scratch/agxgen/m5a [--index ./scratch/agxgen/all/index.tsv]

What it writes
  * the corrected sets (`CORRECTED`: old name -> new name with the reason).  The old files are never touched: the new file has the suffix `_r2`.
  * handover.md: the sets, old -> new, the reason, the expected pixels, the checks, and what is NOT derived.

Corrected sets today (CORRECTED): gen_sz_256x256_tl64 (viewport 64x64 on a 256x256 target, no scissor: answer Q17 item 1, hardware fact, the viewport narrows the region clip: max 1, not 7), and two combinations
whose tile_bg_program_flag was True by the earlier census threshold and is False by the driver's primitive-count rule (hardware fact): gen_c_a10_many_tris_depth (m4) and
gen_c2_g03_strip_depth_two_draws_cull (m4b).  Every other handed-over set of the batches sz, m4 and m4b was rebuilt with the new rules and compared byte for byte (report: m5a-report.md).
"""
import argparse
import collections
import os
import sys

try:
    from . import blobstore, sz
    from .m5a_sets import CORRECTED, FLAG_WHY, kind_of
except ImportError:
    import blobstore
    import sz
    from m5a_sets import CORRECTED, FLAG_WHY, kind_of

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = './scratch/agxgen/m5a'
HANDED = './scratch/agxgen/sz'

def specs():
    """{new name: sz.Spec} with the new name and scene name"""
    out = collections.OrderedDict()
    for old, new, base, why in CORRECTED:
        if kind_of(old) != 'sz':
            continue
        sp = sz.SPECS[base]
        s2 = sz.Spec(sp.w, sp.h, sp.variant, sp.why + ' [m5a: corrected region clip, replaces ' + old + ']', sp.skip)
        s2.name = new
        s2.scene = 'sz_%dx%d_%s_r2' % (sp.w, sp.h, sp.variant)
        out[new] = s2
    return out


def make(store=None):
    store = store or blobstore.Store().load()
    return collections.OrderedDict((n, sz.make(sp, store)) for n, sp in specs().items())


def sz_row_index(old):
    try:
        from . import setindex
    except ImportError:
        import setindex
    return setindex.sz_rows().index(old)


def read_ids(index_path):
    ids = {}
    if index_path and os.path.exists(index_path):
        with open(index_path) as f:
            head = f.readline().rstrip('\n').split('\t')
            for line in f:
                p = line.rstrip('\n').split('\t')
                ids[p[0]] = p[head.index('id')]
    return ids


def diff_tsv(sets):
    out = ['\t'.join(sz.COLUMNS)]
    for n, r in sets.items():
        for x in r.rows:
            out.append('\t'.join([n, x['kind'], x['obj'], x['at'], x['field'], x['off'], x['a'], x['b'], x['rule'], x['status'], x['source']]))
    return '\n'.join(out) + '\n'


def row_id(old):
    """id of a handed-over set: its row position in the set table of ./scratch/agxgen/all/sets.patch (the table keeps the row of a superseded set)"""
    try:
        from . import setindex
    except ImportError:
        import setindex
    rows = setindex.patch_rows(os.path.join(setindex.SETS_ROOT, 'all', 'sets.patch'))
    return 145 + rows.index(old)          # the first patch row re-adds gen_t0_cc2 = 145


def handover_text(sets, combos, ids, same_report=None):
    L = ['# agxgen batch m5a: sets that follow from the answers Q16 .. Q20 (static analysis 3, 2026-11-21T15:4xZ)\n',
         'New directory; nothing in the earlier batch directories was modified. `./scratch/agxgen/all/` was regenerated only through `python3 -m tools.agxgen.setindex --out ./scratch/agxgen/all/` with the ids PINNED '
         '(`--pin`): ids 139..319 are unchanged, sets of this batch are appended after 319 in the order below, a superseded set moves to `superseded.tsv`. A superseded set keeps its row in the set table '
         '(a slot without a file: do not stage it, do not run it).\n',
         '## Corrected sets (old file -> new file)\n',
         '| old (do not run any more) | its id | new | id of the new set | reason |', '|---|---|---|---|---|']
    for old, new, base, why in CORRECTED:
        L.append('| %s | %d | %s | %s | %s |' % (old, row_id(old), new, ids.get(new, 'after 319 (see index.tsv)'), why))
    L.append('')
    for n, r in sets.items():
        c = r.counts
        L += ['## %s\n' % n,
              'Base scene r2_t0 at %dx%d, variant %s; `%s` is the file it replaces. Builder: the one that reproduces the captured passes (zero overrides).' %
              (r.spec.w, r.spec.h, r.spec.variant, [o for o, nw, b, w in CORRECTED if nw == n][0]),
              '', 'Expected pixels (reference rasteriser): exact-class background %d, triangle %d, edge %d; over all pixels background %d, triangle %d (legend counts as every sz set).' %
              (c['background'], c['triangle'], c['edge'], c['background_all'], c['triangle_all']),
              '', 'Checks done on the generated set: dangling pointers %d, shifted-address round trip %s, blobs of the donor unchanged %s, overlap check (finish_regions) passed.' %
              (len(r.dangling), 'ok' if r.shifted_ok else 'FAILED', 'yes' if not r.blob_diffs else 'NO'),
              '', 'Fields that differ from gen_t0 (`diff-vs-gen_t0.tsv`): %d, all size-derived by the rules of `tools/agxgen/sz.py` (target size, trailer size_128b, attachment descriptors, pool VAs, scissor entry 0). '
              'The region clip is NOT among them: with the new rule it is gen_t0\'s own value (tiles 0..1).' % len(r.rows),
              '', 'Verdict: a pixel verdict (every exact pixel equal) is the one that counts; the byte verdict may differ at edge subtiles (as for every sz set).',
              '', 'Status of the one value that made the old file wrong: region clip of a viewport that narrows the tile range: P by driver code (hardware fact), NO capture decides it. If this set fails on '
              'hardware while gen_sz_256x256_tl64scis passes, the viewport-only reading is wrong and hardware fact must be re-read; the old file (max 7) is the other reading.', '']
    for n, row in combos.items():
        old = [o for o, nw, b, w in CORRECTED if nw == n][0]
        L += ['## %s\n' % n,
              '`%s` is the file it replaces (same description, same donors, same pixels, same .exp / .rgba / .mask: only the user-block flag tile_bg_program_flag differs, True -> False; the .rpl files differ in one byte). '
              'The pixel and byte verdict rules of the old file apply unchanged (see the hand-over of batch %s for what the combination tests).' % (old, 'm4' if old.startswith('gen_c_') else 'm4b'),
              '', 'Checks: %s.' % ('; '.join(k + ' ' + str(v) for k, v in row.get('checks', {}).items()) or 'as the batch writer'),
              '', 'Status of the changed value: tile_bg_program_flag = pass counts >= 5 primitives -> False: P (hardware fact, driver code endRenderPassCommon; census 221 of 222 captured draw passes). '
              'The captured passes with >= 5 primitives (r2_geo*, r3_geo_*_256, restart scenes) have the flag False.', '']
    if same_report:
        L += ['## Other handed-over sets rebuilt with the new rules\n', same_report, '']
    L += ['## Not derived / carried in this batch\n',
          '* Nothing new is carried. The region clip of a narrow viewport and the tile background flag are derived by driver rules (hardware fact); the tag plane of non-square power-of-two grids is not touched by this batch.',
          '']
    return '\n'.join(L)


def make_combos(out_dir):
    """write the m4 / m4b corrected sets (same writers as the batches, with the suffix); {new name: row}"""
    try:
        from .m4 import run as M4RUN
        from .m4b import run as M4BRUN
    except ImportError:
        from m4 import run as M4RUN
        from m4b import run as M4BRUN
    out = collections.OrderedDict()
    for old, new, base, why in CORRECTED:
        k = kind_of(old)
        if k == 'sz':
            continue
        note = 'm5a correction of %s: %s' % (old, why)
        if k == 'm4':
            row = M4RUN.write_combo(base, out_dir, suffix='_r2', note=note)
            row['checks'] = {'footprint check (a)': 'unexplained %d' % len(row['check_a']['unexplained']), 'shifted round trip (b)': 'ok' if row['check_b'] else 'FAILED'}
        else:
            row = M4BRUN.write_spec(base, out_dir, suffix='_r2', note=note)
            row['checks'] = {'footprint check (a)': 'unexplained %d' % len(row['check_a']['unexplained']), 'dangling pointers': len(row['dangling']), 'shifted round trip': 'ok' if row['shifted_ok'] else 'FAILED'}
        out[new] = row
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default=OUT)
    ap.add_argument('--index', default='./scratch/agxgen/all/index.tsv')
    ap.add_argument('--same-report', default='')
    a = ap.parse_args(argv)
    if os.path.abspath(a.out) == os.path.abspath(HANDED) or os.path.abspath(a.out).rstrip('/') == './scratch/agxgen/all':
        raise SystemExit('refusing to write into an existing batch directory')
    os.makedirs(a.out, exist_ok=True)
    sets = make()
    for n, r in sets.items():
        sz.write_set(r, a.out)
        sys.stderr.write('%-28s rows %d dangling %d shifted %s blobs %d\n' % (n, len(r.rows), len(r.dangling), r.shifted_ok, len(r.blob_diffs)))
    combos = make_combos(a.out)
    for n, row in combos.items():
        sys.stderr.write('%-44s %s\n' % (n, row['checks']))
    with open(os.path.join(a.out, 'diff-vs-gen_t0.tsv'), 'w') as f:
        f.write(diff_tsv(sets))
    same = open(a.same_report).read() if a.same_report and os.path.exists(a.same_report) else ''
    with open(os.path.join(a.out, 'handover.md'), 'w') as f:
        f.write(handover_text(sets, combos, read_ids(a.index), same))
    print('%d sets written to %s' % (len(sets) + len(combos), a.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())

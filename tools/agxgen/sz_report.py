#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hand-over text of the batch sz (handover.md in the sets directory, the section "Batch sz" of HANDOVER-FOR-HW.md): generated from the Results of sz.make, nothing typed in by hand except the
reading guide.

    python3 -m tools.agxgen.sz_report          # prints the hand-over section for the full ladder (builds every set, writes nothing)
"""
import collections
import os
import sys

try:
    from . import blobstore, build as B, decode as DEC, scenecache, sz
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, build as B, decode as DEC, scenecache, sz

TELLS = {
    'gen_sz_64x64': 'the control: gen_t0 itself (hardware-proven, byte-exact); a failure here is a harness problem, not a size problem',
    'gen_sz_128x128': 'a pass at 2x2 tiles: all size words change (tile counts 4 x 4 of 32 px, data plane 0x10000)',
    'gen_sz_256x256': 'the failing size with the passing program of gen_t0 (vs_min): if this fails the size (not the full-screen vertex program of g12_scis48 / b3_geo*) is the trigger',
    'gen_sz_192x192': 'bisect point between 128 and 256 (3 x 3 tiles of 64 x 64; data plane 0x24000)',
    'gen_sz_96x96': 'bisect point between 64 and 128 (data plane 2 x 2 tiles like 128, the viewport and region clip are those of 96)',
    'gen_sz_160x160': 'bisect point between 128 and 192 (3 x 3 tiles, the extent is not a multiple of the 128 of the previous step)',
    'gen_sz_224x224': 'bisect point between 192 and 256 (4 x 4 tiles of data like 256 but extent 224: region clip 6)',
    'gen_sz_128x64': 'width alone (2 x 1 tiles), height at the passing 64',
    'gen_sz_64x128': 'height alone (1 x 2 tiles), width at the passing 64',
    'gen_sz_256x64': 'width 256 with height 64: separates the width from the tile count (4 x 1 tiles)',
    'gen_sz_64x256': 'height 256 with width 64: separates the height from the tile count (1 x 4 tiles)',
    'gen_sz_512x64': 'width 512 (8 x 1 tiles): beyond the 256 of every failing capture, a thin target',
    'gen_sz_248x248': 'just under 256: partial last tile group (region clip 7, data plane of 4 x 4 tiles)',
    'gen_sz_255x255': 'one pixel under 256 (the captured clear-only size r2_clrsz_255x255 with a draw)',
    'gen_sz_256x256_draw0': 'clear + a draw of vertex count 0 on 256x256: separates "the geometry" from "the pass at this size"',
    'gen_sz_256x256_tl64scis': 'geometry only in the top-left 64x64 by viewport AND tile-aligned scissor (region clip tiles 0..1: only one tile group has geometry, the rest of the target is clear)',
    'gen_sz_256x256_tl64': 'geometry only in the top-left 64x64 by the viewport alone; the region clip is the one NOT DERIVED field (whole render area, as the rule reads it)',
    'gen_sz_128x128_scis48': 'the raster state of g12_scis48 (scissor 48x48 at the origin) on 128x128 with the vs_min triangle (no pixel inside the scissor: the picture is all background)',
    'gen_sz_256x256_scis48': 'the raster state of g12_scis48 on 256x256 with the vs_min triangle; compare with the captured failing set g12_scis48 (same scissor, full-screen vertex program) and with gen_scis48',
}


def capture_differences():
    """typed differences of the captured 256x256 draw passes to the 64x64 gen_t0 pass, size-derived leaves and scissor leaves removed: [(scene, [(path, field, value in capture, value in r2_t0)], blob rows)]"""
    def L(n):
        return DEC.decode_pass(scenecache.load(os.path.join(scenecache.ROOTS['3'], n)), canonical=True)
    base = L('r2_t0')
    out = []
    for n in ('r2_t_scis48', 'r3_geo_10k_256', 'r3_geo_100k_256', 'r3_geo_1m_256'):
        c = L(n)
        rows = [(p, f, DEC.fmt_value(a), DEC.fmt_value(b)) for p, f, a, b in B.leaf_diff(c, base)
                if not sz.classify_size_leaf(p, f) and not sz._is_scissor_field(p, f) and not p.startswith('obj:ScissorEntry') and f != 'pass_id']
        blobs = sorted({x.path.split('.', 1)[1].split('@')[0].rstrip('_') for x in DEC.diff_pass(c, base, normalize_blobs=True, ignore=()) if x.path.startswith('blob.')})
        out.append((n, rows, blobs))
    geo2048 = [(p, f) for p, f, a, b in B.leaf_diff(L('r3_geo_10k_256'), L('r2_geo_10k')) if not sz.classify_size_leaf(p, f) and f != 'pass_id']
    return out, geo2048


def _fmt_counts(r):
    c = r.counts
    tri = ', '.join('%s x %d' % (k, v) for k, v in sorted(c['colours'].items()) if k != c['background_colour'])
    return ('legend: background %d (%s), triangle %d (%s); of these %d / %d are exact-class pixels and %d are edge pixels that may fall either way'
            % (c['background_all'], c['background_colour'], c['triangle_all'], 'ff8040ff' if c['triangle_all'] else '-', c['background'], c['triangle'], c['edge']))


def rules_table():
    L_ = ['| rule | status | what | tested against (size of the capture) | source |', '|---|---|---|---|---|']
    for r in sz.RULES.values():
        ev = ', '.join('%s (%dx%d)' % ((n,) + sz.scene_size(n)) for n in r.evidence)
        L_.append('| %s | %s | %s | %s | %s |' % (r.id, r.status, r.text, ev, r.source))
    return L_


def section(sets, skipped, heading='## Batch sz', level=''):
    """the hand-over text; `heading` is the first line (the HANDOVER-FOR-HW.md section or the title of handover.md)"""
    ro = [n for n in sz.run_order() if n in sets]
    L_ = [heading, '',
          'Target-size ladder asked for in REQUEST-FROM-HW.md (2026-11-21). Sets %s .. %s (ids %d..%d, by position in sets1[] of a development stream after `gen_t0_cc2` = 145; identify by NAME). '
          'Files per set in ./scratch/agxgen/sz/: .rpl .crc .exp .txt .json (the description) .rgba (AGXRGB01, the monitor\'s RGBA8 view) .mask (AGXMSK01, 0 exact / 1 edge); `sets.patch` is ONE patch for openboot/src/agx_rplfile.c; '
          '`diff-vs-gen_t0.tsv` is the machine-generated list of every field that differs from gen_t0 (columns %s).' % (ro[0], ro[-1], sz.expected_id(ro[0]), sz.expected_id(ro[-1]), ', '.join(sz.COLUMNS)), '',
          'Every set is gen_t0 (scene r2_t0: one triangle of vs_min / fs_min, RGBA8, clear 11 22 33 44, one draw) with ONE change: the target size, the raster state of g12_scis48, the viewport, or a draw of vertex count 0. '
          'The pass programs, ESL blocks, pipeline state words and program-property words are the donor\'s (r2_t0) byte for byte at every size (checked: no blob difference to gen_t0 in any set).', '',
          '### How to read a result', '',
          '1. Expectation = the reference rasteriser (tools/agxgen/refrast, 0 mismatches over 28.9 M exact-class pixels of 236 captured scenes). The PIXEL verdict counts: exact pixels (mask 0) equal; edge pixels (mask 1) are the pixels within one pixel of a triangle edge '
          '(either colour; reported, not required). Background colour 11 22 33 44 (RGBA), triangle ff 80 40 ff. The legend counts are the rasteriser\'s over ALL pixels; for the control they are the ones the hardware decode showed for gen_t0_cc2 (background 2744, triangle 1352 with its own clear colour), edge pixels count as the rasteriser decides them.',
          '2. The BYTE verdict (`render 12` against the .exp) may differ at edge subtiles while every pixel is right: the .exp of every set except the control is our codec\'s encoding of the rasteriser image (solid / raw records); the GPU writes compressed records. '
          'The control\'s .exp is the capture\'s own dump (byte-identical to ./scratch/agxgen/m2/gen_t0.exp).',
          '3. Run order: 64, 128, 256, then the rest for bisecting (below). A set whose id is above 8 has no `render 17` loader yet: judge by the decoded-picture legend counts.', '',
          '### Run order, expected id, expected pixels', '',
          '| # | id | set | target | expected pixels (legend counts of the decoded picture) | fields differing from gen_t0 (typed / pools / pointer words) | not derived | what a result tells |', '|---|---|---|---|---|---|---|---|']
    for i, n in enumerate(ro, 1):
        r = sets[n]
        k = collections.Counter(x['kind'] for x in r.rows)
        L_.append('| %d | %d | %s | %dx%d | %s | %d / %d / %d | %s | %s |' % (i, sz.expected_id(n), n, r.spec.w, r.spec.h, _fmt_counts(r), k['typed'], k['segment'], k['pointer'],
                                                                         'yes (below)' if r.not_derived else 'none', TELLS.get(n, r.spec.why)))
    L_ += ['', '### Skipped', '']
    if skipped:
        for n, why in skipped.items():
            L_.append('* **%s**: %s' % (n, why))
    else:
        L_.append('none')
    L_ += ['', '### Rules of the size-derived values (the evidence for each is a captured scene that the builder reproduces with these rules, tests/test_sz.py)', ''] + rules_table()
    L_ += ['', 'Size words that are NOT in any difference table because they do not change with the size, in every captured size: the memory-request words carried with the programs (uma3d_* / ta_uma_* / pipeline_class_838: '
           'the same values at 50x37, 64x64, 256x256, 2048x2048, 4096x4096 for the r2_t0 program class, test_carried_program_words_are_size_independent_in_the_corpus), every pool size except the render target '
           '(0x8000 scratch pools, 0x100000 scissor pool, 0xc0000 depth-bias pool: equal in the captures of 64x64, 256x256 and 2048x2048), the pass-program and pipeline blocks (same store items at 64x64 and 256x256).', '',
           '### Fields not derived by a rule (also asked in the open-questions list "Q17 size ladder")', '']
    seen = collections.OrderedDict()
    for n in ro:
        for nd in sets[n].not_derived:
            seen.setdefault(nd.split(':')[0] if nd.startswith('stream') else nd[:40], []).append((n, nd))
    if not seen:
        L_.append('none')
    for key, lst in seen.items():
        L_.append('* %s' % lst[0][1])
        L_.append('  sets: %s' % ', '.join(n for n, _ in lst))
    L_ += ['', '### Per set: every field that differs from gen_t0', '',
           'Columns: object (decoded object of the pass), at (where it lives: pool+offset), field, off (byte offset of the field inside its struct; ` bit n` = not byte aligned), gen_t0 value, value of this set, rule. '
           'Pool rows give the virtual address / size of a pool of the container; "pointer words" are address-valued words that move with a pool (rule pool_va): their count is in the run table, the rows are in diff-vs-gen_t0.tsv.', '']
    for n in ro:
        r = sets[n]
        L_ += ['#### %s (id %d, %dx%d)' % (n, sz.expected_id(n), r.spec.w, r.spec.h), '', r.spec.why + '.  Expected pixels: ' + _fmt_counts(r) + '.']
        if n == 'gen_sz_64x64':
            L_ += ['', 'No difference: byte-identical to gen_t0 (.rpl, .crc, .exp).', '']
            continue
        L_ += ['', '| object | at | field | off | gen_t0 | value | rule |', '|---|---|---|---|---|---|---|']
        for x in r.rows:
            if x['kind'] == 'pointer':
                continue
            L_.append('| %s | %s | %s | %s | %s | %s | %s%s |' % (x['obj'], x['at'], x['field'], x['off'], x['a'], x['b'], x['rule'], ' (NOT DERIVED)' if x['status'] == 'not derived' else ''))
        np_ = sum(1 for x in r.rows if x['kind'] == 'pointer')
        L_.append('')
        L_.append('Address words that follow the moved pools (rule pool_va): %d rows in diff-vs-gen_t0.tsv.' % np_)
        for nd in r.not_derived:
            L_.append('')
            L_.append('NOT DERIVED: ' + nd)
        L_.append('')
    caps, geo2048 = capture_differences()
    L_ += ['### What is NOT size in the captured 256x256 drawing scenes (the hardware failure is in the size words or exactly here)', '',
           'Typed leaves of the captured pass against r2_t0 (= gen_t0) with the size-derived leaves, the scissor leaves and pass_id removed; blob = the opaque items (ESL blocks, pass programs) whose normalised bytes differ.', '']
    for n, rows, blobs in caps:
        L_.append('* **%s**%s: %s' % (n, ' (= g12_scis48)' if n == 'r2_t_scis48' else ' (b3_geo*)' if 'geo' in n else '',
                                      '; '.join('%s %s %s -> %s' % (p, f, b, a) for p, f, a, b in rows) if rows else 'no other typed leaf'))
        L_.append('  opaque items that differ: %s' % (', '.join(blobs) or 'none'))
    L_ += ['', 'Reading: g12_scis48 differs from gen_t0 in the size words, the scissor and ONE program: the vertex function (vs_full: three constants (-1,-1) (3,-1) (-1,3), a full-screen triangle; vs_min of gen_t0 has six; '
           'the vertex launch ESL block is 96 bytes instead of 128). No flag, mode word or other typed field differs. The three b3_geo* sets differ in the vertex program too (vs_geo: the position is computed from the vertex id by a hash, one constant argument at buffer 0; 30000 / 300000 / 3000000 vertices): '
           'loads_via_buffer_6 F -> T, the buffer-argument words of the D0 pool, the draw count word, f247_flag 1 -> 0 (the pass launches >= 63 primitives: rule f247_flag, P) and tile_bg_program_flag T -> F (the vertex program has a buffer '
           'argument: rule tile_bg_program_flag, H). Geo at 256x256 against the same program at 2048x2048 (r2_geo_10k): %s. '
           'So the captured failing sets cannot be told apart from "another vertex program" by the captures alone; gen_sz_256x256 (the passing program of gen_t0 at 256x256), gen_scis48 and gen_sz_*_scis48 do.' % (
               'only the size-derived words differ (%d non-size leaves)' % len(geo2048) if not geo2048 else 'other leaves: ' + str(geo2048)), '',
           'One coincidence in the proven container of g12_scis48 (read from the .rpl, not decoded): the scissor entry 0 of a 256x256 target is max_x = max_y = 0x100, the 64-bit word `00 01 00 00 00 01 00 00` = 0x10000000100 = '
           '2^40 + 0x100, the shape of a pointer into the USC heap; the proven container lists a relocation site (kind q64, target 0x10000000100) at SCISSOR+0, which g12_vp (64x64) does not have. Our containers list pointers from typed '
           'fields only, so the generated sets at 256 have no such site; the bytes are the same. The USC heap is fixed at 2^40, so a relocation would not move it.', '',
           '### Verdicts sz (hardware run writes here)', '']
    return '\n'.join(L_) + '\n'


def short_section(sets, skipped):
    """the section for HANDOVER-FOR-HW.md: the full text without the rules table and the per-set tables (they stay in ./scratch/agxgen/sz/handover.md)"""
    parts = section(sets, skipped, heading='## Batch sz').split('\n### ')
    keep = [parts[0]] + [p for p in parts[1:] if not p.startswith(('Rules of the size-derived', 'Per set: every field'))]
    txt = '\n### '.join(keep)
    return txt.replace('### How to read a result', '### How to read a result (full tables of every differing field, the rules and their evidence: ./scratch/agxgen/sz/handover.md and diff-vs-gen_t0.tsv)', 1)


def write(out_dir, sets, skipped):
    txt = section(sets, skipped, heading='# agxgen batch sz: target-size ladder (hand-over)')
    txt = txt.replace('### Verdicts sz (hardware run writes here)\n', '### Verdicts sz (hardware run writes here)\n')
    with open(os.path.join(out_dir, 'handover.md'), 'w') as f:
        f.write(txt)
    return txt


def main(argv=None):
    store = blobstore.Store().load()
    sets, skipped = {}, {}
    for n, sp in sz.SPECS.items():
        if sp.skip:
            skipped[n] = sp.skip
        else:
            sets[n] = sz.make(sp, store)
    sys.stdout.write(short_section(sets, skipped) if '--short' in (argv or sys.argv[1:]) else section(sets, skipped))
    return 0


if __name__ == '__main__':
    sys.exit(main())

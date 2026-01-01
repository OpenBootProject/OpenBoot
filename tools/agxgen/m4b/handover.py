#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hand-over of the M4b sets: handover.md (run order, per set: composition, expected legend, what a failure would tell, honesty columns), sets.patch (on top of ./scratch/agxgen/m3f/sets.patch), sets.rows

    python3 -m tools.agxgen.m4b.handover --out ./scratch/agxgen/m4b [--prev ./scratch/agxgen/m3f/sets.patch]
"""
import argparse
import json
import os
import re
import sys

from tools.agxgen.m4b import make

FIRST_ID = 304                                  # the m3f patch adds ids 281 .. 303

# name -> what a failure would tell
TELLS = {
    'c01_depth_blend_2draw': 'alpha blending on a depth pass (blend + depth32f: the blend pipeline joined from r_bl_alpha, a pass-level depth attachment from r_dep_d32): if the colours are wrong where the depth test passes the blend / join is wrong; if the overlap shows a blended mix the depth test is not applied to the blended fragment',
    'c07_depth_cmp3': 'a third draw on a depth pass (stream records for the extra draw), or one of the depth functions greater_equal / not_equal against values written by earlier draws; the builder part (donor r_dep_d32, no join) is a captured pass shape',
    'c08_bias_equal3': 'the depth bias of a raster state applied to a depth EQUAL test of a later draw (a missing bias would let the equal draws pass: blue shows) or the bias array entry for a second / third draw',
    'c13_strip_depth': 'triangle strips on a depth pass (no captured depth pass draws a strip): primitive field / strip winding handling with a depth attachment; the gradient colours test the vertex order of the strip',
    'g01_depth_write_toggle': 'a depth_write = false draw in the middle of a pass (the depth state record of draw 2) or three draws on a depth pass; if only g01 fails, the write-less record is wrong',
    'g02_depth128_three_draws_vp_scissor': 'depth target at 128x128 with draws (zls size / tag words, depth range remap, viewport + scissor on a depth pass); run g01 first: a failure of g02 with g01 passing is the size, the viewport / depth range or the scissor',
    'g03_strip_depth_two_draws_cull': 'strip + cull + depth together (cull of a strip triangle in the middle of the strip, two strip draws, greater_equal against the first strip); c13 first',
    'g04_d32s8_depth_fail_stencil_chain': 'the stencil depth-fail operation (increment_clamp) or the stencil value written by one draw read by another on a d32s8 pass; the ref per draw; the stencil plane is compared host-side (.stencil.bin), the colour decides the first verdict',
    'g05_ms4_depth_three_draws': 'three draws on the 4x multisampled depth pass (r3_ms4_depth, 2 draws captured), depth EQUAL per sample',
    'g06_blend_strips_two_draws': 'blending across a draw boundary (the second draw blends over the first result) or the strip primitive under blend; alpha out = src alpha rule',
    'g07_mrt4_two_draws': 'four targets with two draws (the second draw over the first in all four targets) and a scissor; target 1..3 are compared host-side (.color<k>.bin)',
    'g08_depth16_three_draws': 'three draws on a depth16 pass: compare functions on D16-rounded values (no monitor pixel path: byte verdict or host compare of .depth.bin)',
    'g09_depthonly_96x80_three_draws': 'depth-only pass at a size other than 64x64 with three draws and a depth range; no colour attachment: byte verdict / .depth.bin only',
    'g10_s8_three_draws_invert_dec_replace': 'stencil operations invert / decrement_wrap / replace with write masks combined on one byte over three draws (stencil plane host-side)',
    'h01_fspos_then_fs2': 'a pipeline switch between two different fragment programs in one pass with a launch joined from another capture: the joined launch\'s items, the re-placed heap records or the stream records of the second launch; if the colours of the first triangle are wrong, the join (r2_t_fspos launch) is wrong; if only the second is wrong, the second launch (a captured one)',
    'h02_wmask_none_then_fs2': 'colour write mask NONE in the FIRST launch of a two-launch pass (the mask lives in the pipeline\'s fragment record, joined from r2_t_wmask0): if the first triangle appears, the mask word of the joined launch is not honoured',
    'h03_fs2_then_fspos_vs2_vp_scissor': 'fs_pos under an off-centre viewport + scissor: if the gradient follows the viewport instead of the framebuffer position the position input is wrong; the joined launch 0 is r2_t_fs2',
    'h04_vs2_then_fs2_scissor32': 'vertex-program change vs_min2 -> vs_min with a tile-aligned scissor; launch 0 joined from r2_t_vs2',
    'h05_three_launches_a_b_a_scissor_vp': 'three launches (the captured A, B, A) under a viewport and scissor with a vertex window (1..3) no capture draws; no join: a failure means viewport / scissor or the window, not a join',
    'h06_fspos_then_fs2_128': 'h01 at 128x128: a failure with h01 passing is the size rules (user block, D1, region clip) of a two-launch pass',
    'h07_wmask_none_then_pos_192': 'size 192x192 with a write-masked first launch and fs_pos; a failure with h02 and h06 passing is the 192 size on a two-launch pass',
    'h08_fspos_then_min_two_joins': 'two joined launches (r2_t_fspos launch 0, the later launch of r2_t_2pso_same) in a context donor that has neither: the compose.join of both; run after h01 and h04',
}


def rows_of_patch(path):
    return re.findall(r'^[+ ]    S1\("([^"]+)"\)', open(path).read(), re.M)


def patch_text(names, prev_patch):
    """a hunk after the last S1 row of ./scratch/agxgen/m3f/sets.patch (applied on top of it)"""
    t = open(prev_patch).read()
    rows = re.findall(r'^\+    S1\("([^"]+)"\)', t, re.M)
    m = re.search(r'^@@ -(\d+),(\d+) \+(\d+),(\d+) @@', t, re.M)
    start_new, n_new = int(m.group(3)), int(m.group(4))
    last_line = start_new + n_new - 4                 # line of the last S1 row (3 trailing context lines: #undef, #define, blank)
    ctx = rows[-4:-1]
    add = ['-    S1("%s");\n' % rows[-1], '+    S1("%s")\n' % rows[-1]] + ['+    S1("%s")\n' % n for n in names[:-1]] + ['+    S1("%s");\n' % names[-1]]
    start = last_line - len(ctx)
    old_n, new_n = len(ctx) + 1 + 3, len(ctx) + len(add) - 1 + 3
    return ('--- a/openboot/src/agx_rplfile.c\n+++ b/openboot/src/agx_rplfile.c\n@@ -%d,%d +%d,%d @@\n' % (start, old_n, start, new_n) + ''.join('     S1("%s")\n' % n for n in ctx) + ''.join(add)
            + ' #undef S1\n #define AGX_RPLF_NSET3 (sizeof sets3 / sizeof sets3[0])\n \n')


def order(summ):
    """run order: category 1 first (captured-footprint, no join), then one join, then more; inside a category simplest first (fewer typed fields differ, then name)"""
    return sorted(summ, key=lambda n: (summ[n]['category'], summ[n]['check_a']['n_fields'], n))


def fmt_legend(lg):
    out = []
    for k, v in lg.items():
        ex = ', '.join('%s: %d' % kv for kv in list(v['exact'].items())[:8])
        ed = ', '.join('%s: %d' % kv for kv in list(v['edge'].items())[:6])
        out.append('%s [%s] exact-class: %s%s; edge: %s%s' % (k, v['kind'], ex, ' ...' if len(v['exact']) > 8 else '', ed or 'none', ' ...' if len(v['edge']) > 6 else ''))
    return '<br>'.join(out)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--prev', default='./scratch/agxgen/m3f/sets.patch')
    a = ap.parse_args(argv)
    summ = json.load(open(os.path.join(a.out, 'summary.json')))
    names = order(summ)
    sets = ['gen_c2_' + n for n in names]
    with open(os.path.join(a.out, 'sets.patch'), 'w') as f:
        f.write('# sets.patch (M4b): S1 rows of the second-round combination sets, ids from %d (after the m3f patch, ids 281 .. 303); apply AFTER ./scratch/agxgen/m3f/sets.patch; identify the sets by NAME\n' % FIRST_ID)
        f.write(patch_text(sets, a.prev))
    with open(os.path.join(a.out, 'sets.rows'), 'w') as f:
        f.write(''.join('    S1("%s")\n' % s for s in sets))
    L = ['# agxgen M4b hand-over: second round of combination sets (no capture has these passes; the expected image is computed by the reference rasteriser)', '',
         'Sets: %d; names gen_c2_<name>; per set .rpl .crc .exp .txt (provenance, legend, checks) .json (description) .rgba / .mask (colour target 0, the monitor\'s RGBA8 view and the confidence classes) and '
         '.<target>.bin / .mask for depth / stencil / MRT 1..3. Expected ids from %d in the run order below (sets.patch); identify by NAME.' % (len(names), FIRST_ID), '',
         '## How to read a result', '',
         '1. The PIXEL verdict counts: every EXACT-class pixel (mask 0) must equal the expected image; EDGE pixels (mask 1) are reported only. The legend column gives "colour: count" of the exact-class pixels (the colours the '
         'hardware side decodes) and the edge pixels separately; the counts of the exact colours must be matched by the decoded picture (an exact-class pixel that has another colour is a failure).',
         '2. A BYTE verdict (.exp) can fail at edge subtiles with every pixel right (the GPU writes compressed records, fbc.py writes solid / raw records).',
         '3. Colour target 0 of 4-byte formats: the monitor pixel path (render 11 / 17 / 16 as in the M4 hand-over); depth, stencil, D16, MRT 1..3, the depth-only sets: byte verdict or the host compare of the .bin with its .mask.',
         '4. Run order = categories: 1 = captured-footprint, no join (the context donor is the scene with the description\'s own key; only free properties and the draw count / primitive differ from captures); 2 = one launch joined '
         'from another capture; 3 = two or more joined launches or a hand-named context donor. A failure of a set of category 1 explains failures later in the list; stop at the first failure of a group.',
         '5. Sets with a GRADIENT (c13 vertex colours, every fs_pos set: h01, h03, h06, h07, h08) have many distinct exact colours with count 1-3: judge those by comparing the decoded picture with the .rgba under the .mask, not by the colour counts; the flat-colour sets are judged by the counts.',
         '6. None of this ran on hardware. The honesty columns are in the second table; the context donor of a set with joins carries the scene block, driver tables, pass programs and the VARIANT record sizes of its USC / ETAB chain (placement may differ from what macOS writes: Q19 A / Q20 C).', '',
         '## Run order', '', '| # | id | set | cat | composition | what is new (property interactions no capture and no round-1 set has) | expected legend | what a failure would tell |', '|---|---|---|---|---|---|---|---|']
    for i, n in enumerate(names, 1):
        s = summ[n]
        L.append('| %d | %d | gen_c2_%s | %d | %s | %s | %s | %s |' % (i, FIRST_ID + i - 1, n, s['category'], s['composition'], s['why'] + (' INTERACTIONS: ' + '; '.join(s['interplay']) if s['interplay'] else ''), fmt_legend(s['legend']), TELLS[n]))
    L += ['', '## Honesty columns', '', '| set | footprint source | context donor | launches (own / joined scene:launch) | items carried rather than derived | pass-program key captured with these pipelines |', '|---|---|---|---|---|---|']
    for n in names:
        h = summ[n]['honesty']
        L.append('| gen_c2_%s | %s | %s | %s | %s | %s |' % (n, h['footprint_source'], h['context'], ', '.join(h['launches']), '%s; field classes %s' % (h['carried'], h['field_classes']), '; '.join(h['pass_key_with_pipelines'])))
    L += ['', '## Checks', '', '| set | typed fields differing from the nearest capture | unexplained | stream-shift groups | builder-only groups | dangling | shifted round trip |', '|---|---|---|---|---|---|---|']
    for n in names:
        s = summ[n]
        a_ = s['check_a']
        L.append('| gen_c2_%s | %d vs %s | %d | %s | %s | %d | %s |' % (n, a_['n_fields'], s['nearest'], len(a_['unexplained']), ', '.join(a_['shift']) or '-', ', '.join(a_['builder_only']) or '-', len(s['dangling']), s['shifted_ok']))
    open(os.path.join(a.out, 'handover.md'), 'w').write('\n'.join(L) + '\n')
    print('%d sets, first id %d' % (len(names), FIRST_ID))


if __name__ == '__main__':
    main()

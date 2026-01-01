#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""hand-over of the M4 sets: handover.md (run order, per set: what is new, expected verdict, what a failure would tell, cautions), sets.patch, sets-m4.rows

    python3 -m tools.agxgen.m4.handover --out ./scratch/agxgen/m4 [--prev-dir ./scratch/agxgen/m3c]
"""
import argparse
import glob
import json
import os
import re
import sys

from tools.agxgen import gensets
from tools.agxgen.m4 import make

# run order: simplest first.  name -> (what a failure would tell, caution)
ORDER = ['a15', 'a12', 'a13', 'a14', 'a11', 'a01', 'a03', 'a04', 'a02', 'a10', 'a05', 'a06', 'a07', 'a08', 'a09', 'a16', 'b08', 'b09', 'b10', 'b01', 'b03', 'b02', 'b04', 'b06', 'b05', 'b13', 'b14', 'b07', 'b12', 'b11']

TELLS = {
    'a15': ('a size that is not a multiple of the 64x64 tile, with a draw: the descriptor size fields (D1 width / height - 1, tag), render_width / height, region clip, scissor entry 0, trailer size of the layout rules (formats.rt_layout) are wrong for 100x70; '
            'the scissor rule (x 13..83, y 7..59) shows as a wrong rectangle edge', 'the target allocation is the first non-power-of-two draw target: if the whole image is wrong the layout (tag plane size, alloc) is the suspect, not the scissor'),
    'a12': ('the strip alternation or the cull rule: culled triangles drawn (the left block) means cull_front / cull_back / front_face_ccw bits (stream cull record) are wrong for strips; kept triangles missing means the index list block (strip primitive, 6 vertices) is wrong',
            'colours are interpolated (approx class at code boundaries only); only 6 vertices, captured strip has 5'),
    'a13': ('index list block of an indexed draw: first index (byte offset 4 -> the `start` / buffer_words_m1 fields), index count 6 or the base vertex 2: a wrong first index draws a degenerate or shifted quad, a wrong base vertex draws the junk vertices (top right corner) instead',
            'the index buffer holds 8 u16; vertex 7 does not exist (never read when the first index is honoured)'),
    'a14': ('indirect draw arguments read by the GPU (index count 6, 2 instances, first index 2, base vertex 1): the argument words live in the constants pool (scene table); a wrong first index / base vertex shifts or collapses the quad, a wrong instance count shows one instance',
            'refrast hand-checks only the coverage and the tint difference of the two instances (vs_inst); the indirect-argument buffer is data of the description'),
    'a11': ('instancing together with scissor and viewport: instance count 4 -> `instances` field of the draw part; scissor (9,11,41,37) -> x 9..49: instance 2 must be cut at x 50 and instance 3 absent', 'vs_inst tints each instance with a factor that is negative for the 4th: clamped, but it is fully outside the scissor anyway'),
    'a01': ('four rules at once: the viewport sub-rectangle (translate / scale x, y, z of the viewport record: depth range 0.25..0.75 -> depths 0.35 / 0.55), scissor entry 1 = viewport ∩ scissor (the builder emits x 6..42, y 10..38: the intersection), '
            'back cull with ccw front (a blue pixel at (26,19) = the culled triangle was drawn), depth less across two draws',
            'depth is compared as float32; the scissor ∩ viewport reading (clip to both) is the P rule validated on sub-rect viewports only without an extra scissor'),
    'a03': ('depth compare greater_equal / not_equal (never captured): the depth function codes in the front / back face records; depth clear 0.0', 'the depth image is 0.3 where covered and 0.0 elsewhere: byte compare of the depth plane is meaningful here'),
    'a04': ('depth compare never and less_equal with an exactly equal depth (0.5 vs the clear value 0.5)', 'the depth plane is 0.5 everywhere (the never draw writes nothing): the colour image carries the verdict; equality of float32 0.5 is exact'),
    'a02': ('the depth-bias array: entry 0 carries the bias when the FIRST draw is biased, entry 1 the unbiased state: if the pixels are right the rule `depth-bias entry 0 always valid` holds in this order; wrong green / red overlap means the bias landed in the other draw', 
            'the bias formula is H (r_depth_bias captured only the negative constant on the second draw): the expected depth 0.44039535 is the captured sign; a 1-ulp deviation of the depth plane is expected and not a fail (approx class)'),
    'a10': ('66 primitives (>= 63) on a depth pass: the user-block flag byte +0x247 is 0 for >= 63 direct primitives (captured only on non-depth passes); a missing second draw or truncated vertex counts show the stream part counts (99 vertices per draw)', 'small triangles: only 1323 exact-class pixels, 2773 are edge class'),
    'a05': ('stencil with a non-trivial reference and masks: front / back stencil records (compare, read mask, write mask), `stencil_ref` in the face records for each draw, the stencil clear 0x0a; expected stencil 0x3a / 0x3b / 0x0a', 'stencil and depth are both stored: compare the stencil plane (byte compare or the .stencil.bin) as well as the colour'),
    'a06': ('stencil8 plane: increment_wrap through the overlap (0xfe -> 0xff -> 0x00) and the clear 0xfe; scissor / viewport with a stencil-only attachment', 'the stencil plane is a sub-range of the constants pool (small plane): the compare of the plane is the one of the captured r3_st_s8_store'),
    'a07': ('three clear values at once (colour 54a81cfc, depth 0.3, stencil 0x5a): the clear words in the attachment sets and the depth / stencil clear of the pass; a green triangle at z 0.4 must be hidden by the cleared depth 0.3', 'the colour clear 0.99 alpha = 252.45 -> 0xfc (rounding half cases avoided by choice of values)'),
    'a08': ('depth16 with a remapped depth range 0.1..0.9 and a scissor: D16 depth encoding of a remapped z (0x570a / 0x2e14), the D16 attachment words', 'no pixel verdict path for the 16-bit depth plane (the monitor list has no depth16 format): the .exp byte compare only; the colour image has a pixel verdict'),
    'a09': ('a pass without colour attachment with a depth range, cull and scissor: the no-colour attachment rules (nocolour_attach) with new raster state', 'depth plane only: byte verdict (.exp) or .depth.bin on the host side; there is no .rgba'),
    'a16': ('wireframe fill with cull and a scissor: line rasterisation H rules; only the background (exact) and line pixels (edge class) are in the image', 'a verdict can only demand the exact-class pixels (the background and the unfilled interior); the lines are reported, not required'),
    'b08': ('bgra8 storage with a scissor, cull and a viewport: the swizzled write state; the .rgba file is the monitor\'s RGBA view (blue and red swapped back)', 'the clear colour is converted per channel; every tie value was avoided'),
    'b09': ('rgb10a2 with scissor / viewport and a clear colour never captured', 'the pixel file is the monitor\'s view (raw bytes of the 32-bit word as r, g, b, 255): a pixel verdict compares the packed word bytes'),
    'b10': ('sRGB8 with cull and a scissor: the sRGB encoder of interpolated colours is approx class (860 pixels); only the background and the coverage are exact', 'accept the approx pixels within 2 codes; the corpus maximum is 1 code'),
    'b01': ('alpha blending of three overlapping translucent triangles in ONE draw (blend order = primitive order) with a culled fourth: blend state words per draw; blue in the result means the cull failed', 'alpha 0.4 / 0.2 chosen so that no channel sits on a half code; refrast blends in float32 on the stored 8-bit value'),
    'b03': ('blend colour (0.25, 0.5, 0.75, 0.5) never captured with a sub-rect viewport and scissor: D5 blend-constant words', 'the blend constant lives in the D5 table, an inline constant: all four floats are new'),
    'b02': ('float blending into rgba16f: float32 arithmetic rounded toward zero on store (refrast OBS 2): all values are exact halves, so truncation and rounding agree here', 'bytes: halves; the pixel file is the monitor\'s RGBA8 view of the halves'),
    'b04': ('MSAA 4x with scissor, viewport and cull: per-sample coverage under a scissor (edges are edge class), resolve of flat colours', 'MSAA edge pixels (partial coverage) are edge class: report only'),
    'b06': ('MSAA 2x with a scissor not on the 2x2 quad grid', 'as b04'),
    'b05': ('MSAA 8x with three overlapping triangles and a clear colour never captured', '822 edge-class pixels: the sample pattern at 8x is the captured one'),
    'b13': ('MSAA 4x + depth32f (r3_ms4_depth key, builder rule msaa_depth of m3d) with less / less_equal and a remapped depth range 0.2..0.8, scissor, cull: the multisample depth is stored but cannot be read back, so only the colour verdict exists; green in the overlap = less_equal with equal depth passed', 'NOT COMPARED: the multisample depth plane'),
    'b14': ('fragment depth output (0.4) with depth cleared to 0.0 and greater / greater_equal: the depth-output block (m3d rule depth_output) with other compare functions; depth plane 0.4 where covered, 0.0 elsewhere', 'the depth output ignores the vertex z (0.9 / 0.1)'),
    'b07': ('four render targets with a scissor, viewport and cull: only colour target 0 has a monitor read-back (pack.make_expected); targets 1..3 are provided as .color<k>.bin + masks for a host-side compare', 'the shader writes colour, colour.gbra, a constant and a constant: targets 2 / 3 are constant where drawn'),
    'b12': ('rgba8 mip-mapped texture, nearest filter with repeat addressing (the captured repeat scene is linear) and uv up to 3 / 2, with cull, viewport, scissor: sampler record (filter / address mode fields), texture state', 'nearest sampling: pixels near a texel boundary are approx class (690): only the exact ones are required'),
    'b11': ('BC1 texture with mirror_repeat addressing and a nearest sampler: BC1 decode at the hardware level is approx class (1767 pixels): tolerance 2 codes; mirror folding of the coordinate at 16 texels', 'BC1 4-colour weights 21/64, 43/64 (REFRAST.md OBS 8) are the rule; a systematic 1..2 code deviation of the interpolated palette entries is expected, a wrong texel is not'),
}


def short(n):
    return n.split('_', 1)[0]


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--prev-dir', default='./scratch/agxgen/m3c')
    a = ap.parse_args(argv)
    summ = json.load(open(os.path.join(a.out, 'summary.json')))
    names = {short(n): n for n in summ}
    order = [names[k] for k in ORDER if k in names]
    assert sorted(order) == sorted(summ), set(summ) ^ set(order)
    # the rows of the earlier patches: M2 (7) + m3a / m3b / m3c sets; the last row of the m3c patch is the one this patch extends
    m3c = open(os.path.join(a.prev_dir, 'sets.patch')).read()
    tail = re.findall(r'^\+    S1\("([^"]+)"\)', m3c, re.M)
    prev_len = int(re.search(r'^@@ -(\d+),', m3c, re.M).group(1)) - 216 + len(tail) - 1            # the patch re-adds the old last row without its semicolon: one + line is not a new row
    prev = ['<row %d>' % i for i in range(prev_len - 4)] + tail[-4:]
    sets = ['gen_c_' + n for n in order]
    with open(os.path.join(a.out, 'sets.patch'), 'w') as f:
        f.write('# sets.patch: S1 rows of the agxgen M4 combination sets (positions continue after %d rows: the M2 rows and the m3a / m3b / m3c patches; the first M4 set would be %d at trunk f6e1ac98)\n' % (prev_len, 139 + prev_len))
        f.write('# against openboot/src/agx_rplfile.c of a development stream f6e1ac98 WITH ./scratch/agxgen/m2, m3a, m3b, m3c sets.patch applied (in that order); the hunk context is the end of the m3c patch (%s)\n' % tail[-1])
        f.write('# ids are POSITIONS in sets1[], not identities: another batch (m3d) is written at the same time and takes the same slot behind m3c: identify the sets by NAME, merge by hand or use sets-m4.rows (the S1 lines)\n')
        f.write(gensets.patch_text_after(sets, prev))
    with open(os.path.join(a.out, 'sets-m4.rows'), 'w') as f:
        f.write(''.join('    S1("%s")\n' % s for s in sets))
    L = ['# agxgen M4 hand-over: combination sets (no capture has these passes; the expected image is computed by the reference rasteriser)', '',
         'Sets: %d (tier A %d, tier B %d); names gen_c_<name>; files per set: .rpl .crc .exp .txt (provenance) .json (description) .rgba (AGXRGB01, colour target 0, the monitor\'s RGBA8 view) .mask (AGXMSK01) '
         'and .<target>.bin / .mask for other targets. ids are positions: identify by NAME (sets.patch / sets-m4.rows).' % (len(order), sum(1 for n in order if n[0] == 'a'), sum(1 for n in order if n[0] == 'b')), '',
         '## How to read a result', '',
         '1. The PIXEL verdict is the one that counts. Every EXACT-class pixel (mask 0) must equal the expected image byte for byte; APPROX (2) within 2 codes (8 / 16 bit) or 1e-5 (float); EDGE (1) is reported (count, max error), not required; UNDEFINED (3) is skipped.',
         '2. A BYTE verdict (`render 12`, the .exp) can fail at edge subtiles with every pixel right: the GPU writes compressed records where fbc.py writes solid / raw records. Do not read a byte FAIL with a pixel PASS as a failure.',
         '3. Pixel path for 4-byte-class colour targets: `agxfw render 11 <id>; agxfw render 17 <id>` (loads /agxreplay/<name>.rgba), `render 9 1`, run, `render 16 <fmt arg>` (the view is agx_fbc_to_rgba8 of the target, reproduced in run.rgba_view). '
         'Depth / stencil planes, the 16-bit depth, MRT targets 1..3 and the multisample depth have NO monitor pixel path: byte verdict (.exp) or the host-side compare of `.depth.bin` / `.stencil.bin` / `.color<k>.bin` with the `.mask`.',
         '4. Run order: tier A first, simplest first (below). A failure of a simpler set explains a failure of a later one: stop at the first failing set of a group and look at "what a failure would tell".', '',
         '## Run order', '', '| # | id (position) | set | donor of the blobs | what is new (no capture has it) | expected pixel verdict | what a failure would tell | cautions |', '|---|---|---|---|---|---|---|---|']
    for i, n in enumerate(order, 1):
        s = summ[n]
        co = s['counts'].get('color0') or next(iter(s['counts'].values()))
        extra = ''.join(', %s exact %d / edge %d' % (k, v['exact'], v['edge']) for k, v in s['counts'].items() if k != 'color0' and k.startswith(('depth', 'stencil')) and v['exact'] + v['edge'])
        verdict = ('colour 0: exact %d, edge %d, approx %d must be %s' % (co['exact'], co['edge'], co['approx'], 'equal / within tolerance') if 'color0' in s['counts'] else 'depth only: exact %d, edge %d' % (co['exact'], co['edge'])) + extra
        t = TELLS[short(n)]
        L.append('| %d | %d | gen_c_%s | %s | %s | %s | %s | %s |' % (i, 139 + prev_len + i - 1, n, s['donor'], s['new'], verdict, t[0], t[1]))
    L += ['', '## Donors and the layout policy', '',
          'Every set takes its blobs from the donor scene shown (a captured scene the builder reproduces with zero overrides; non-reproduced scenes are excluded as donors). The vertex-data layout policy (inline / region) is a harness choice recorded in each .txt.', '']
    open(os.path.join(a.out, 'handover.md'), 'w').write('\n'.join(L) + '\n')
    print('%d sets, patch against %d earlier rows' % (len(order), prev_len))


if __name__ == '__main__':
    main()

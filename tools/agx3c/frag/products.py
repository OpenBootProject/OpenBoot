# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The first products for the generator: python3 -m tools.agx3c.frag.products [--out ./scratch/agx3c-build/s1]

Each row: product name, GLSL source (frag/glsl/*.frag), render target format, constants policy. The names the generator asked for: t0_const (0, .75, 1, 1), const_ctl (= the captured fs_min
re-emitted: the control of the s1_t0 pair), vary, vary_swizzle, float10, branch, loop; plus the other re-emits and S1b1 variants. Every product has X.fs.s, X.fs.generic.s, X.fs.rec.bin, X.fs.json
(and X.fs.own.rec.bin when the own encoder can emit a long form: none of these can).
"""
import argparse
import json
import os
import sys

from tools.agx3c.frag import compile as C

GLSL = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'glsl')
FMT = 'rgba8_unorm'
PRODUCTS = [
    # name, source, consts
    ('t0_const', 't0_const', 'ldimm'),
    ('const_ctl', 'fs_min', 'ldimm'),          # re-emit of the captured fs_min (code/691bc61bec028d0a): bytes == the capture
    ('const_ctl2', 'fs_min2', 'ldimm'),        # code/6126c706587cdf67
    ('const_other', 'const_other', 'ldimm'),
    ('vary', 'fs_vary', 'ldimm'),              # code/e903c53751da5bb3
    ('vary_swizzle', 'vary_swizzle', 'ldimm'),
    ('vary_half', 'vary_half', 'ldimm'),
    ('pos', 'fs_pos', 'ldimm'),                # code/b350b6bfe17f3b02
    ('front', 'fs_front', 'ldimm'),            # code/4af078dad9100bc9
    ('layer_uniform', 'fs_layer', 'uniform'),  # code/6a06918f9959eaaf, constants in U0..U2
    ('float10', 'float10', 'ldimm'),
    ('branch', 'branch', 'ldimm'),
    ('loop', 'loop', 'ldimm'),
]


def build(out):
    rows = []
    for name, src, consts in PRODUCTS:
        m = C.compile_fragment(os.path.join(GLSL, src + '.frag'), FMT, out, name=name, consts=consts)
        rows.append((name, m['record_size'], m['schedule']['adopted_from_capture'], m['precedent']['tiers'], m['record_sha256'][:12]))
    return rows


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', default='./scratch/agx3c-build/s1')
    a = ap.parse_args(argv)
    rows = build(a.out)
    for r in rows:
        print('%-14s record %#5x  schedule %-24s %s  %s' % (r[0], r[1], r[2] or 'generic', r[4], r[3]))
    json.dump({n: {'record_size': s, 'schedule': sch, 'record_sha256_12': h} for n, s, sch, _t, h in rows}, open(os.path.join(a.out, 'products.json'), 'w'), indent=1)
    return 0


if __name__ == '__main__':
    sys.exit(main())

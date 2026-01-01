#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""lint_all: every hand-written kernel of the table, assembled, run through lint_lastuse. Prints a JSON object {kernel name: [[drop offset, register, re-read offset], ...]} for the kernels with a
violation (empty object = clean). Kernel set: gen_ktab.table() (including gen_ktab_tails), the gen_ktab_fix2 kernels (fma variants, register kernels, register-count variants, benchmark, texture programs) and
the replay controls of gen_replay2.our_shaders() (built from the gpu-perf worktree: skipped when it is missing). Own process because gen_replay2.our_shaders() loads another gen_ktab.

  ./scratch/agxmetal-g17x/emu/uv/bin/python tools/agx3asm/lint_all.py [--names]
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.argv = sys.argv[:1] + [a for a in sys.argv[1:] if a == '--names']


def kernels():
    import gen_ktab as G
    import gen_ktab_fix2 as F
    import agx3asm as A
    out = {}
    src = G.sources()
    for e in G.table():
        out[e['name']] = A.assemble(src[e['name']])
    for m in ('fix', 'keep', 'r2', 'r4', 'bug'):
        out['f2_fma8_' + m] = F.asm(F.fma_lines(m))
    for d in (32, 64, 96, 128, 140):
        out['f2_regs%d' % d] = F.asm(F.regs_lines(d))
    out['f2_regs32_q'] = F.asm(F.regs_lines(32, True))
    for nm, a in (('d112', (112, 112, 113)), ('d120', (120, 120, 121)), ('d124', (124, 124, 125)), ('d126', (126, 126, 127)), ('d127', (127, 127, 128)), ('t127', (126, 126, 0)), ('t128', (127, 127, 0)),
                  ('sp130', (8, 130, 131)), ('d4', (4, 4, 5)), ('d7', (7, 7, 0))):
        out['f2_regv_' + nm] = F.asm(F.regs_var(*a))
    out['f2_regs_long'] = F.asm(F.regs_long())
    out['f2_bench_apple'] = F.asm(F.bench_lines(None))
    out['f2_bench_2048'] = F.asm(F.bench_lines(2048))
    for n in ('read', 'sample', 'write'):
        out['f2_tex_' + n] = F.tex_code(n)
    perf = '<repo>/tools/agx3asm'
    if os.path.isdir(perf):
        import gen_replay2 as R
        _, xs = R.our_shaders()
        for n, c in xs.items():
            out['x_' + n] = c
    return out


def main():
    import lint_lastuse as L
    ks = kernels()
    bad = {n: [list(b) for b in L.lint(c)] for n, c in ks.items()}
    bad = {n: b for n, b in bad.items() if b}
    if '--names' in sys.argv:
        print(len(ks), 'kernels linted')
    print(json.dumps(bad, sort_keys=True))


if __name__ == '__main__':
    main()

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 item 7: the hardware hand-over set ./scratch/agxgen/k5/ (listing, json, black-box bytes, README with the precedent of every instruction shape).

    python3 -m tools.agx3c.asm.k5 [--root ./scratch/agxgen/k5]

Sets: peephole/ = k03 k04 k08 k09 k10 k11 compiled with --peephole=all (compare into the flag, constant-shift immediates, region CSE: shapes with hardware precedent);
glsl/ = GLSL compute shaders of kernels/glsl (some with --peephole=all); skip/ = h17_skip with the skip jump (op482 after the push, shape of cf_jnone_fwd); unproven/ = --peephole-unproven=all outputs (shapes WITHOUT precedent: for the hardware run to decide).
Bytes: every .bin / .hex / .bytes.json comes from the black box assembler (asm/blackbox.py); nothing here is encoded by the own encoder. Nothing has run on hardware."""
import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.asm import blackbox as B  # noqa: E402
from tools.agx3c.asm import pipeline as P  # noqa: E402
from tools.agx3c import glsl as G  # noqa: E402

OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
GL = os.path.join(HERE, '..', 'kernels', 'glsl')
PEEP = ['--peephole=all']
UNP = ['--peephole=all', '--peephole-unproven=all']
SETS = [
    ('peephole', 'kernel', ['k03', 'k04', 'k08', 'k09', 'k10', 'k11'], PEEP),
    ('glsl', 'glsl', ['h02_hash', 'h07_ifelse', 'h08_loop', 'h09_while', 'h10_pushconst', 'h14_cmp_rr', 'h15_cmp_imm', 'h16_loop_cmp'], PEEP),
    ('skip', 'glsl', ['h17_skip'], PEEP + ['--peephole=skip']),
    ('unproven', 'kernel', ['k03'], UNP),
]


def build(root: str):
    """compile every set (the S7 behaviour: `--precedent=off`, the compiler before fix pass 1), bytes by the black box, one X.precedent.tsv per kernel from the precedent database"""
    from tools.agx3c.asm import precedent as PR
    db = PR.load_db()
    produced = []
    for setname, kind, names, flags in SETS:
        d = os.path.join(root, setname)
        os.makedirs(d, exist_ok=True)
        for n in names:
            fl = flags + ['--precedent=off']
            if kind == 'kernel':
                r = subprocess.run([os.path.join(OUT, 'agx3c'), 'compile', n, '--out', d, '--seeds', '4'] + fl, capture_output=True, text=True)
                if r.returncode:
                    raise SystemExit('%s: %s' % (n, r.stderr))
                path, nm = os.path.join(d, n + '.agx3s'), n
            else:
                st, msg, nm = G.compile_glsl(os.path.join(GL, n + '.comp'), d, 4, extra=fl)
                if st != 'ok':
                    raise SystemExit('%s: %s %s' % (n, st, msg))
                os.unlink(os.path.join(d, n + '.spv'))
                path = os.path.join(d, n + '.agx3s')
            P.run(nm, 'compact', d, listing=path, quiet=True)
            data = open(path[:-6] + '.bin', 'rb').read()
            PR.write_tsv(path[:-6] + '.precedent.tsv', data, db)
            produced.append((setname, nm, flags, PR.kernel_summary_md(nm, data, db)))
    return produced


def readme(root, produced):
    L = ['# k5: S7 peephole and GLSL kernels (agxgen, stream agx3c)', '',
         'Nothing here has run on hardware. Listings are the compiler\'s (`tools/agx3c`, register policy compact, `--precedent=off` = the behaviour before fix pass 1); `.bin` / `.hex` / `.bytes.json` are the OUTPUT OF THE BLACK BOX assembler (listing in, bytes out, bytes back through its `dis`; '
         '`.bytes.json` records the tool and the hashes); the own encoder encoded nothing here. `X.json` carries the dispatch, the inputs of 4 seeds and the expected words (the NIR evaluator, which agrees with the strict interpreter on the listing and on the bytes: '
         '`X.pipeline.json`). Dispatch and buffer layout as in k1 to k4 (`cfg` in the json).', '',
         '| set | kernel | compiler switches |', '|---|---|---|']
    for s, n, f, _md in produced:
        L.append('| %s | %s | %s |' % (s, n, ' '.join(f)))
    L += ['', '## Precedent per kernel (GENERATED from the precedent database: tools/agx3c/asm/precedent.py; `X.precedent.tsv` has every instruction)', '',
          'Database = kernels of the kernel table with PASS / RETRY_PASS, disassembled by the black box `dis`, keyed by id, operand kinds, encoded length, modifier per operand position, wait / token fields, semantic immediates. '
          'The black box picks the encoded length itself, so the short forms are `other length` everywhere.', '']
    for setname in ('peephole', 'glsl', 'skip', 'unproven'):
        L += ['### %s' % setname, '']
        for s, n, f, md in produced:
            if s == setname:
                L += [md, '']
    L += ['## What each switch changes', '',
          '* `--peephole=cmp`: `op12297` (compare into a register) + `op11169` (flag from the register) become ONE `op11169 FLAG0 = (a cc imm)` (cc 9 / a / c / e) or `op11170 FLAG0 = (a cc b)` (cc c / d / e); '
          'a test of `x != 0` that only feeds zero tests reads x itself (k09: `a & 1`).',
          '* `--peephole=imm`: `ldimm` + `op15312` -> `op15311`; `ldimm` + `op16959` -> `op16957` (the g3_i8_sx forms; precedent only with the shift amount 24: the amount is data, the shape is the same).',
          '* `--peephole=cse`: an instruction equal to an earlier one of the same control-flow-free span is dropped (no new shape).',
          '* `--peephole=skip`: `op482 #0x0, @L` right after the push of a nest 1 if scope, `L:` in front of its pop (skip/h17_skip: arm of 7 instructions): jump taken when no lane enters; shape of cf_jnone_fwd (PASS), but that kernel\'s jump is never taken (review F2): h17 is the first test of a taken op482. One more instruction.',
          '* `--peephole-unproven=imm`: `op17166` + `ldimm` -> `op17165` (lshr by immediate) and `op12592` + `ldimm` -> `op12591` (a - imm8): in no hardware-passed kernel. `unproven/` only.', '',
          'Questions for the hardware run: run `peephole/` and `glsl/` as ordinary kernel-table kernels (they use the S1 / S2 / S5 / S6 layouts: `h10_pushconst` uses two raw argument slots, the unrun ktabx feature); '
          'run `unproven/k03` to decide op17165 (lshr by immediate: shift amount in operand 5, width #0x20 in operand 6 as in op15311).']
    open(os.path.join(root, 'README.md'), 'w').write('\n'.join(L) + '\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default='./scratch/agxgen/k5')
    a = ap.parse_args()
    ok, why = B.available()
    if not ok:
        raise SystemExit(why)
    produced = build(a.root)
    readme(a.root, produced)
    print('%d kernels under %s' % (len(produced), a.root))


if __name__ == '__main__':
    main()

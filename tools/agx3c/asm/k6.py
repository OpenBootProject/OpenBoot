# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, item E: the hardware hand-over set ./scratch/agxgen/k6/ under the strict precedent default (`--precedent=strict`).

    python3 -m tools.agx3c.asm.k6 [--root ./scratch/agxgen/k6]

Layout: <set>/X.agx3s (listing), X.json (dispatch, inputs, expected words), X.bin / X.hex / X.bytes.json (BLACK BOX bytes), X.pipeline.json (host checks of the bytes),
X.precedent.tsv (every instruction with its verdict against the precedent database: asm/precedent.py), README.md (run order, per kernel the generated precedent summary).
Sets: compact/ = k01..k30 (register policy compact, default switches; k12 refused, k16 and k26 are long), peephole/ = k03 k04 k08 k09 k10 k11 with --peephole=all,
glsl/ = the GLSL shaders of kernels/glsl (some with --peephole=all), skip/ = h17_skip with --peephole=skip, unproven/ = what the compiler flags as without precedent (k12 --unproven,
k03 with --peephole-unproven=all). Bytes: black box assembler only; the own encoder encodes nothing. Nothing here has run on hardware.
The older sets k1 k2 k1-ra k2-ra k3 k4 k5 are not touched: they were made with `--precedent=off` behaviour (the compiler before this pass)."""
import argparse
import collections
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.asm import blackbox as B  # noqa: E402
from tools.agx3c.asm import pipeline as P  # noqa: E402
from tools.agx3c.asm import precedent as PR  # noqa: E402
from tools.agx3c import glsl as G  # noqa: E402

OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
GL = os.path.join(HERE, '..', 'kernels', 'glsl')
PEEP = ['--peephole=all']
UNP = ['--peephole=all', '--peephole-unproven=all']
ALL_K = ['k%02d' % i for i in range(1, 31)]
SETS = [
    ('compact', 'kernel', [k for k in ALL_K if k != 'k12'], []),
    ('peephole', 'kernel', ['k03', 'k04', 'k08', 'k09', 'k10', 'k11'], PEEP),
    ('glsl', 'glsl', ['h01_addk', 'h02_hash', 'h03_shifts', 'h04_float', 'h05_select', 'h06_ifstore', 'h07_ifelse', 'h08_loop', 'h09_while', 'h10_pushconst', 'h11_2d', 'h12_minmax',
                      'h13_bools', 'h14_cmp_rr', 'h15_cmp_imm', 'h16_loop_cmp'], PEEP),
    ('skip', 'glsl', ['h17_skip'], PEEP + ['--peephole=skip']),
    ('unproven', 'kernel', ['k03', 'k12'], None),
]


def compile_one(setname, kind, n, flags, d):
    if kind == 'kernel':
        fl = flags
        if setname == 'unproven':
            fl = (['--unproven'] if n == 'k12' else UNP)
        r = subprocess.run([os.path.join(OUT, 'agx3c'), 'compile', n, '--out', d, '--seeds', '4'] + fl, capture_output=True, text=True)
        if r.returncode:
            return None, (r.stdout + r.stderr).strip()[-300:], fl
        return os.path.join(d, n + '.agx3s'), n, fl
    st, msg, nm = G.compile_glsl(os.path.join(GL, n + '.comp'), d, 4, extra=flags)
    if st != 'ok':
        return None, '%s %s' % (st, msg), flags
    sp = os.path.join(d, n + '.spv')
    if os.path.exists(sp):
        os.unlink(sp)
    return os.path.join(d, n + '.agx3s'), nm, flags


def build(root: str):
    db = PR.load_db()
    produced, refused = [], []
    for setname, kind, names, flags in SETS:
        d = os.path.join(root, setname)
        os.makedirs(d, exist_ok=True)
        for n in names:
            path, nm, fl = compile_one(setname, kind, n, flags, d)
            if path is None:
                refused.append((setname, n, nm))
                continue
            P.run(nm, 'compact', d, listing=path, quiet=True)
            data = open(path[:-6] + '.bin', 'rb').read()
            PR.write_tsv(path[:-6] + '.precedent.tsv', data, db)
            produced.append({'set': setname, 'name': nm, 'flags': fl, 'path': path, 'summary': PR.summary_counts(data, db), 'md': PR.kernel_summary_md(nm, data, db), 'forms': PR.forms_without_exact(data, db)})
    return produced, refused


def run_order(produced):
    """most to least precedented: sets in the order compact / peephole / glsl / skip, unproven last; within that: kernels with no instruction without ANY precedent first, then by the
    fraction of instructions with exact precedent"""
    def key(p):
        s = p['summary']
        return (p['set'] == 'unproven', s['none'] > 0 or s['other_immediate'] > 0, -(s['exact'] / max(1, s['instructions'])), s['none'], s['instructions'])
    return sorted(produced, key=key)


def readme(root, produced, refused):
    L = ['# k6: the hardware hand-over under the strict precedent default (agxgen, stream agx3c, fix pass 1)', '',
         'Nothing here has run on hardware. Listings are the compiler\'s with the default `--precedent=strict` (forms with exact hardware precedent wherever the compiler can choose: op12297 result immediates `#1, #0`; no last-use drop on the index of a device load; '
         'the threadgroup access in the op13231 / op14203 form of g3_tg_rev_i; the push never takes the token-8 wait (a proven carrier `op11079 Rx, #0x80000000, #0, Rx` in front of it); op15311 / op16957 with an amount other than 24 only behind the unproven switch). '
         '`.bin` / `.hex` / `.bytes.json` are the OUTPUT OF THE BLACK BOX assembler (listing in, bytes out, bytes back through its `dis`). The own encoder encoded nothing. `X.json` carries dispatch, inputs of 4 seeds and expected words.', '',
         '## Where the precedent comes from', '',
         'ONE database (`tools/agx3c/tests/data/precedent_db.json`, built by `python3 -m tools.agx3c.asm.precedent build`): the kernels of the hardware kernel table with a PASS or RETRY_PASS verdict, disassembled by the black box `dis`, '
         'keyed by instruction id, operand kinds, ENCODED LENGTH, the value of every modifier / last-use field per operand position, the wait / token fields and, where the value is semantic, the immediates. '
         'Verdict per instruction (`X.precedent.tsv`): exact precedent / other length / other modifier / other immediate / no precedent, with the name of a passed kernel. '
         'Replays (Apple code) are NOT in the database: a form that exists only there shows as without precedent here. Kernels with PASS and also a FAIL / HANG in their history are marked `mixed` in the database (the table was regenerated after failures).', '',
         '**The black box chooses the encoded length itself** (the shortest form its operand values allow; a listing cannot ask for the 14-byte form of an instruction whose operands would also fit 8): '
         'the short forms of op12715 (2 bytes; hardware 8), op443 / op14496 / op17880 (4; hardware 10), op12297 (10; hardware 14) and others are therefore listed as `other length` in every kernel. They rest on the assumption that the short encodings are valid; '
         'hardware fact says Apple\'s own emitter writes the short ldimm. See docs/BACKEND.md "precedent" for the experiments.', '',
         '## Run order (most to least precedented)', '',
         '| # | set | kernel | instructions | exact | other length | other modifier | other immediate | none |', '|---|---|---|---|---|---|---|---|---|']
    for i, p in enumerate(run_order(produced), 1):
        s = p['summary']
        L.append('| %d | %s | %s | %d | %d | %d | %d | %d | %d |' % (i, p['set'], p['name'], s['instructions'], s['exact'], s['other_length'], s['other_modifier'], s['other_immediate'], s['none']))
    L += ['', '`unproven/` kernels are for the hardware run to decide; run them last. Kernels with an instruction that has no precedent at all (op615 / op14982 stack ops, op606 from a uniform, ...) come after the others.', '', '## Per kernel: the forms without exact precedent (generated)', '']
    for setname in [s[0] for s in SETS]:
        L += ['### %s' % setname, '']
        for p in produced:
            if p['set'] == setname:
                L += [p['md'], '']
    if refused:
        L += ['## Refused by the compiler', ''] + ['* %s/%s: %s' % r for r in refused] + ['']
    L += ['## Corrections to the older hand-over sets (not edited there)', '',
          '* k2 / k2-ra README and docs/BACKEND.md claimed "hardware kernels have op602 with 0x1000000 and 0x80000000": no kernel of the table has `op602 #0x80000000`; the only push with a wait word is `op602 #0x1000000` (cf_loop_apple_w1). The older sets k2 k2-ra k5 (peephole/k10, glsl/h08_loop) contain it.',
          '* k3 README cites g3_tg_rev_i / i2k / i32k as precedent of `op14209` / `op13237` with an immediate base: the black box disassembles those kernels as `op14203` / `op13231` (static base, 8 operands); the only passed kernel with ids 14209 / 13237 is g3_tg_rev_u (uniform base U4/2). k6/compact/k15 uses the op14203 / op13231 form.',
          '* k1-ra README: "There are no bytes": the directory has black-box bytes since stage Bytes (the json says `"bytes": null` for the listing contract). k3 / k4 README: "`seeds` = 4 more input sets": `seeds[0]` equals the top-level set, so there are 4 sets in total. S7 report: "17 shaders in kernels/glsl": there are 27 (14 + h17 + 12 refused).', '',
          '## Not verified', '',
          '* Nothing ran on hardware. Short encodings (see above) have no precedent in the table; the order above is by the database, not by a hardware result.',
          '* Whether a PASS verdict in the table belongs to today\'s bytes of a `mixed` kernel.',
          '* `skip/h17_skip`: cf_jnone_fwd, the precedent of the skip jump, never takes its jump on any input of the table (review F2: 0 of 2 executions; the only table kernel with a taken `op482` is cf_br_f_lt: HANG_FAULT 1, PASS 1). h17 is the FIRST hardware test of a taken op482 with the start-relative displacement of op478. Run it with inputs where every lane enters (jump not taken) before the shipped seeds.',
          '* Waits and tokens: the compiler rotates the rld tokens 1..7 and waits with the token of the pending result; wait bits other than those the database has for that instruction id are listed as `other modifier` (97 instructions over the set). The last-use bit is compared per operand position: most `other modifier` rows are `#0x0` where the passed kernels have `#0x10` or `#0x20` at that position (op12297 1200, op11082 386, op14496 162, op15312 124); these rest on the uniform last-use rule of ISA reference section 2.']
    open(os.path.join(root, 'README.md'), 'w').write('\n'.join(L) + '\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default='./scratch/agxgen/k6')
    a = ap.parse_args()
    ok, why = B.available()
    if not ok:
        raise SystemExit(why)
    produced, refused = build(a.root)
    readme(a.root, produced, refused)
    print('%d kernels, %d refused under %s' % (len(produced), len(refused), a.root))
    for r in refused:
        print('  refused', r)


if __name__ == '__main__':
    main()

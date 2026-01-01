# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""k7: the hardware hand-over under `--precedent=replay` (agxgen, step 2 of the twin task, after the analysis results E18 / E19).

    python3 -m tools.agx3c.asm.k7 [--root ./scratch/agxgen/k7]      (OUT = directory of the agx3c binary, default ./scratch/agx3c-build/agx3c)

Same kernels and sets as k6 (asm/k6.py SETS), compiled with `--precedent=replay`: strict, relaxed exactly where the answers say P: the push takes the token-8 wait into its own wait field again
(E19.1, no carrier), the index register of a device load may carry the last-use drop (E19.4). Kept: `op12297 #1, #0` (E19.3: the swapped pair is U), the threadgroup form op13231 / op14203
(E19.8 calls the uniform base Apple's; the back end has no rule that knows which uniform holds the threadgroup base, so it is not produced). Bytes: black box (X.bin / X.hex / X.bytes.json),
twins from the own encoder (X.own.*, asm/twin.py), X.precedent.tsv with the two tiers (tier 1 kernel table, tier 2 `replay precedent by analysis result`, asm/precedent.py)."""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.asm import blackbox as B  # noqa: E402
from tools.agx3c.asm import k6 as K6  # noqa: E402
from tools.agx3c.asm import pipeline as P  # noqa: E402
from tools.agx3c.asm import precedent as PR  # noqa: E402
from tools.agx3c import glsl as G  # noqa: E402

FLAG = ['--precedent=replay']


def compile_one(setname, kind, n, flags, d):
    if kind == 'kernel':
        fl = flags
        if setname == 'unproven':
            fl = (['--unproven'] if n == 'k12' else K6.UNP)
        fl = list(fl) + FLAG
        r = subprocess.run([os.path.join(K6.OUT, 'agx3c'), 'compile', n, '--out', d, '--seeds', '4'] + fl, capture_output=True, text=True)
        if r.returncode:
            return None, (r.stdout + r.stderr).strip()[-300:], fl
        return os.path.join(d, n + '.agx3s'), n, fl
    fl = list(flags) + FLAG
    st, msg, nm = G.compile_glsl(os.path.join(K6.GL, n + '.comp'), d, 4, extra=fl)
    if st != 'ok':
        return None, '%s %s' % (st, msg), fl
    sp = os.path.join(d, n + '.spv')
    if os.path.exists(sp):
        os.unlink(sp)
    return os.path.join(d, n + '.agx3s'), nm, fl


def build(root: str):
    db = PR.load_db()
    produced, refused = [], []
    for setname, kind, names, flags in K6.SETS:
        d = os.path.join(root, setname)
        os.makedirs(d, exist_ok=True)
        for n in names:
            path, nm, fl = compile_one(setname, kind, n, flags, d)
            if path is None:
                refused.append((setname, n, nm))
                continue
            P.run(nm, 'compact', d, listing=path, quiet=True)
            data = open(path[:-6] + '.bin', 'rb').read()
            PR.write_tsv(path[:-6] + '.precedent.tsv', data, db, replay=True)
            produced.append({'set': setname, 'name': nm, 'flags': fl, 'path': path, 'summary': PR.summary_counts(data, db, replay=True), 'forms': PR.forms_without_exact(data, db, replay=True)})
    return produced, refused


def run_order(produced):
    def key(p):
        s = p['summary']
        return (p['set'] == 'unproven', s['none'] > 0 or s['other_immediate'] > 0, -((s['exact'] + s['replay']) / max(1, s['instructions'])), s['none'], s['instructions'])
    return sorted(produced, key=key)


def readme(root, produced, refused):
    L = ['# k7: the hardware hand-over under `--precedent=replay` (agxgen, stream agx3c, after the analysis results E18 / E19)', '',
         'Nothing here has run on hardware. Same kernels and sets as k6 (k6 is untouched), listings from the compiler with `--precedent=replay`: the strict default of k6, relaxed exactly where the analysis results say P: '
         '(E19.1) a push takes the token-8 wait into its own wait field again (`op602 #0x80000000, FLAG0, #n`, no `op11079` carrier), (E19.4) the index register of a device load may carry the last-use drop `#0x10`. '
         'Kept as in k6: `op12297 #1, #0` (E19.3: the swapped pair is U), the threadgroup access in the `op13231` / `op14203` form (E19.8 calls the uniform base Apple\'s, proven in g3_tg_rev_u and rp2t_tg_reduce, '
         'but nothing in the back end knows which uniform register holds the threadgroup base, so the rule cannot produce it), op15311 / op16957 only with the amount 24 (the answers give instance counts, no other amount).', '',
         'Files per kernel X: `X.agx3s` listing, `X.json` dispatch / inputs / expected words, `X.bin` `X.hex` `X.bytes.json` = BLACK BOX bytes (control), `X.own.bin` `X.own.hex` `X.own.bytes.json` = own-encoder twin (test; section "Twin bytes (own encoder)" below), '
         '`X.precedent.tsv` = per instruction the verdict of the BLACK BOX bytes against both tiers.', '',
         '## Two precedent tiers', '',
         '1. kernel-table tier: `tools/agx3c/tests/data/precedent_db.json`, the PASS / RETRY_PASS kernels of the kernel table disassembled by the black box (as in k6).',
         '2. replay tier: `tools/agx3c/tests/data/replay_precedent.json`, one entry per form that an analysis result (E19.1, E19.2, E19.4; cited in the entry) names in hardware-passed replay kernels, which we may not disassemble. '
         'Verdict `replay precedent by analysis result (E19.x, kernel name, offset)` replaces `other length` / `other modifier` / `no precedent` only where the answer states exactly the form (id, operand shape, length; a modifier statement carries the instruction text). '
         'Where an answer states the id and length but not the operand kinds, the shape taken is the only one the id has in the kernel table (recorded as `shape_basis` in the entry). Entries without a stated length (E19.6 op615) are recorded but not promoted.', '',
         'Still without precedent in BOTH tiers (the columns `other length`, `other modifier`, `other immediate`, `none` below): e.g. op12297 / op12290 / op15312 / op11082 / op12592 last-use values at positions the kernel table never shows, op574 and op17166 lengths, '
         'op615 / op14982 stack forms, op606 from a uniform, op14203 / op13231 at 8 bytes, op13582 8, op13519 10 (E19.2: not passed in those forms).', '',
         '## Run order (most to least precedented, both tiers)', '',
         '| # | set | kernel | instructions | exact (kernel table) | replay precedent | other length | other modifier | other immediate | none |', '|---|---|---|---|---|---|---|---|---|---|']
    for i, p in enumerate(run_order(produced), 1):
        s = p['summary']
        L.append('| %d | %s | %s | %d | %d | %d | %d | %d | %d | %d |' % (i, p['set'], p['name'], s['instructions'], s['exact'], s['replay'], s['other_length'], s['other_modifier'], s['other_immediate'], s['none']))
    L += ['', 'Run order of a boot: for each kernel the control `X.bin` and the test `X.own.bin` in the same boot; `unproven/` last. Nothing else is claimed.', '',
          '## Per kernel: forms that still have no precedent of either tier (generated; black-box bytes)', '']
    for setname in [s[0] for s in K6.SETS]:
        L += ['### %s' % setname, '']
        for p in produced:
            if p['set'] != setname:
                continue
            s = p['summary']
            L.append('- **%s**: %d instructions: %d exact (kernel table), %d replay precedent, %d other length, %d other modifier, %d other immediate, %d none.' % (
                p['name'], s['instructions'], s['exact'], s['replay'], s['other_length'], s['other_modifier'], s['other_immediate'], s['none']))
            for k, (n, v, dd) in sorted(p['forms'].items(), key=lambda kv: (-kv[1][0], kv[0]))[:8]:
                L.append('    - %d x %s: %s (%s)' % (n, k, v, dd[:140]))
            if len(p['forms']) > 8:
                L.append('    - ... %d more forms: see %s.precedent.tsv' % (len(p['forms']) - 8, p['name']))
        L.append('')
    if refused:
        L += ['## Refused by the compiler', ''] + ['* %s/%s: %s' % r for r in refused] + ['']
    open(os.path.join(root, 'README.md'), 'w').write('\n'.join(L) + '\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default='./scratch/agxgen/k7')
    a = ap.parse_args()
    ok, why = B.available()
    if not ok:
        raise SystemExit(why)
    produced, refused = build(a.root)
    readme(a.root, produced, refused)
    from tools.agx3c.asm import twin as TW
    TW.run(a.root)
    TW.append_readme(a.root)
    print('%d kernels, %d refused under %s' % (len(produced), len(refused), a.root))


if __name__ == '__main__':
    main()

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""k8: k7 (`--precedent=replay`) with the k25 fix (agxgen, 2026-11-21): no stack reload within ST_LD_GAP = 4 instructions after the store of the same word (the compiler forwards the register, pads reloads that
a predecessor block's store would reach; docs/BACKEND.md "stack store -> reload distance").

    python3 -m tools.agx3c.asm.k8 [--root ./scratch/agxgen/k8]      (OUT = directory of the agx3c binary, default ./scratch/agx3c-build/agx3c)

Same 52 kernels and sets as k6 / k7, `--precedent=replay` as k7, black-box bytes, X.precedent.tsv, own-encoder twins (asm/twin.py, same four proofs). Per kernel the README states whether the listing and
the black-box bytes X.bin differ from k6 (hardware ran k6: 51 of 52 passed, k25 failed) and from k7, what that means for the inherited hardware verdict, and the smallest store -> reload distance
(static, listing order; dynamic, executed instructions on the interpreter over all seeds). Nothing here has run on hardware."""
import argparse
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', '..'))
from tools.agx3c.asm import blackbox as B  # noqa: E402
from tools.agx3c.asm import k6 as K6  # noqa: E402
from tools.agx3c.asm import k7 as K7  # noqa: E402
from tools.agx3c.interp import ktab, runner, stackgap, textasm  # noqa: E402

K6_ROOT = './scratch/agxgen/k6'
K7_ROOT = './scratch/agxgen/k7'
HW_K6_FAIL = {('compact', 'k25')}        # hardware result of k6 (HANDOVER-FOR-HW.md RESULTS kernels k6, 2026-11-21): 51 of 52 PASS, k6_compact_k25 FAIL


def dynamic_min(listing_path, json_path):
    """smallest store -> reload distance (executed instructions, one simdgroup, same word and lane) over all seeds on the strict interpreter with the token model; None = no reload follows a store.
    Also returns whether every seed gave the expected words with Machine.stack_lag = 4 (the device model with the full lag)."""
    d = json.load(open(json_path))
    prog = textasm.load(open(listing_path).read())
    c = d['cfg']
    best, ok = 1 << 60, True
    for sd in d['seeds']:
        for lag in (0, 4):
            cfg = ktab.Cfg(grid=tuple(c['grid']), local=tuple(c['local']), tgmem=c['tgmem'], w0bits=0, nbuf=c['nbuf'], nin=c['nin'], nout=c['nout'], ninit=len(c.get('init', [])), init=list(c.get('init', [])),
                           slot_off={int(a): b for a, b in c['slot_off'].items()}, xin={int(a): b for a, b in sd.get('xin', {}).items()}, frame=c.get('frame', 0), rawmask=c.get('rawmask', 0),
                           raw={int(a): b for a, b in sd.get('raw', {}).items()})
            k = ktab.Kernel(0, d['name'], 0, d['fk'], b'', sd['inp'], sd['expw'], cfg)
            m = runner.setup(k, strict=True, prog=prog)
            m.tokens = True
            m.stack_lag = lag
            m.run()
            got = runner.out_words(m, m.out_words)[:len(sd['expw'])]
            ok = ok and got == sd['expw'] and not m.violations
            best = min(best, m.stack_min)
    return (None if best == 1 << 60 else best), ok


def table(root, produced):
    rows = []
    for p in K7.run_order(produced):
        base = p['path'][:-6]
        nm = os.path.basename(base)
        rel = os.path.join(p['set'], nm)
        lst = open(base + '.agx3s').read()
        r = {'set': p['set'], 'name': p['name']}
        for tag, ref in (('k6', K6_ROOT), ('k7', K7_ROOT)):
            rl = os.path.join(ref, rel + '.agx3s')
            rb = os.path.join(ref, rel + '.bin')
            r[tag + '_list'] = os.path.exists(rl) and open(rl).read() == lst
            r[tag + '_bin'] = os.path.exists(rb) and open(rb, 'rb').read() == open(base + '.bin', 'rb').read()
        r['static'] = stackgap.min_distance(lst)
        r['dynamic'], r['lag4_ok'] = dynamic_min(base + '.agx3s', base + '.json')
        r['fwd_stores'] = len(re.findall(r'^op615 .*, #0x0  ;', lst, re.M))
        r['stores'] = len(re.findall(r'^op615 ', lst, re.M))
        r['hw_fail'] = (p['set'], p['name']) in HW_K6_FAIL
        rows.append(r)
    return rows


def yn(b):
    return 'yes' if b else 'no'


def verdict(r):
    if r['hw_fail']:
        return 'k6 FAILED on hardware; this is the fixed kernel: MUST RUN'
    if r['k6_list'] and r['k6_bin']:
        return 'inherits the k6 PASS (listing and X.bin identical to k6)'
    if r['k6_list']:
        return 'listing identical but X.bin differs from k6: run'
    return 'differs from k6: run (no verdict to inherit)'


def readme_extra(rows):
    n = len(rows)
    same = [r for r in rows if r['k6_list'] and r['k6_bin']]
    L = ['## k25 fix and what k8 inherits from the k6 run', '',
         'Hardware ran k6 (strict precedent default): 51 of 52 PASS, `compact/k25` FAIL (its reload of stack word 1 stood one instruction after the store of the same word and read the previous content; '
         'k25-debug-report.md). k8 = k7 (`--precedent=replay`) + the compiler fix: **no stack reload within 4 instructions after the store of the same word** (hardware: distance 1 fails, 5 passes (k23), 2..4 unknown, treated as unsafe '
         'until the hardware ladder answers; `--stack-gap=2` lowers the limit). Mechanism: the reader of a spilled value that comes within the gap of its store takes the register (store forwarding); a reload that a store in a predecessor block '
         '(loop exit, back edge, join) would reach gets dead `ldimm` pads in front of it (none needed by any kernel of this set: see the pad column of the tests, `compact/k25` and `k26` are the only kernels that change at all). '
         'Phi copies that the allocator may still remove count 0 in the distance, labels count 0.', '',
         '**Modifier of the forwarded store.** The store of a value that is read again after it carries `#0x0` on its source operand (`op615 ..., R0, #0x0`). The last-use pass would give it `#0x20` (near hint), which has no hardware precedent; '
         '`#0x10` (last use, the only value Apple\'s stack stores show: E19.6) is wrong here because the register is read again. `#0x0` also has no precedent on op615 (the kernel table has no op615 at all): it is reported, not hidden: '
         'every op615 is `no precedent` in `X.precedent.tsv`, the column "forwarded stores" below counts the ones with `#0x0` (a form of the fix, not of k6).', '',
         '**Inherited verdicts.** A k8 kernel whose listing AND black-box bytes `X.bin` are identical to k6\'s is the same program that already passed on hardware and inherits that verdict; %d of %d are in that class. '
         'The rest differs from k6 and must run: k25 (the fix), k26 (store/reload pairs at distance 3 forwarded, allocation shifts), and the kernels that `--precedent=replay` changes (k7 vs k6: E19.4 drops the index last-use bit of device loads). '
         'k8 vs k7: only `compact/k25` and `compact/k26` differ (the column "differs from k7 listing").' % (len(same), n), '',
         '| kernel | k6 hardware | differs from k6 in listing | X.bin differs from k6 | differs from k7 listing | verdict | min store->reload distance (listing order) | (interpreter, all seeds) | stack stores | forwarded stores `#0x0` | lag-4 device model ok |',
         '|---|---|---|---|---|---|---|---|---|---|---|']
    for r in rows:
        L.append('| %s/%s | %s | %s | %s | %s | %s | %s | %s | %d | %d | %s |' % (
            r['set'], r['name'], 'FAIL' if r['hw_fail'] else 'PASS', yn(not r['k6_list']), yn(not r['k6_bin']), yn(not r['k7_list']), verdict(r),
            r['static'] if r['static'] is not None else '-', r['dynamic'] if r['dynamic'] is not None else '-', r['stores'], r['fwd_stores'], yn(r['lag4_ok'])))
    L += ['', 'Kernels not produced: h12_minmax, h13_bools (refused by the compiler, as in k6 / k7).', '']
    return L


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default='./scratch/agxgen/k8')
    ap.add_argument('--no-twins', action='store_true')
    a = ap.parse_args()
    ok, why = B.available()
    if not ok:
        raise SystemExit(why)
    produced, refused = K7.build(a.root)
    K7.readme(a.root, produced, refused)
    rows = table(a.root, produced)
    p = os.path.join(a.root, 'README.md')
    t = open(p).read().replace('# k7: the hardware hand-over under `--precedent=replay`', '# k8: k7 (`--precedent=replay`) with the k25 fix', 1)
    i = t.index('## Two precedent tiers')
    t = t[:i] + '\n'.join(readme_extra(rows)) + '\n' + t[i:]
    open(p, 'w').write(t)
    json.dump(rows, open(os.path.join(a.root, 'k8-table.json'), 'w'), indent=1)
    if not a.no_twins:
        from tools.agx3c.asm import twin as TW
        TW.run(a.root)
        TW.append_readme(a.root)
    print('%d kernels, %d refused under %s' % (len(produced), len(refused), a.root))


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 differential fuzz: `agx3c fuzz7` (random NIR programs: straight-line, if / else, one loop, sub-word memory, 2-D ids, divisions, spilling under a per-program register
limit, kernel arguments by raw slot) -> listing + json; every listing that compiled runs on the STRICT interpreter (last-use bits, stack frame, raw slots) on 8 seeded input sets
and is compared word for word with the NIR evaluator's output stored in the json (and no stray write, no strict violation).

    python3 tools/agx3c/fuzz7.py --from 0 --count 10000 --jobs 16 --out ./scratch/agx3c-scratch-s7/f7 [--report FILE]

Reports: programs run, compiled, refused by reason (digits in the message folded), mismatches (with the first differing word), spilled / args / loop counts.
"""
import argparse
import collections
import concurrent.futures as cf
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..'))
OUT = os.environ.get('OUT', './scratch/agx3c-build/agx3c')
SENT = 0xdeadbeef


def fold_reason(msg: str) -> str:
    msg = re.sub(r'\b0x[0-9a-f]+\b', 'N', msg)
    msg = re.sub(r'\d+', 'N', msg)
    return msg.strip()[:160]


def check_one(jp: str, nseeds: int = 8):
    """-> None (equal on every seed) or a description of the first difference"""
    from tools.agx3c.interp import ktab, lastuse, runner, textasm
    from tools.agx3c.interp import ops  # noqa: F401
    d = json.load(open(jp))
    text = open(jp[:-5] + '.agx3s').read()
    prog = textasm.load(text)
    lint = lastuse.lint(prog)
    if lint:
        return 'last-use lint: %s' % (lint[0],)
    c = d['cfg']
    for sd in d['seeds'][:nseeds]:
        raw = {int(a): b for a, b in sd.get('raw', {}).items()}
        cfg = ktab.Cfg(grid=tuple(c['grid']), local=tuple(c['local']), tgmem=c['tgmem'], nbuf=c['nbuf'], nin=c['nin'], nout=c['nout'], ninit=len(c.get('init', [])),
                       init=list(c.get('init', [])), slot_off={int(a): b for a, b in c['slot_off'].items()}, xin={int(a): b for a, b in sd.get('xin', {}).items()},
                       frame=c.get('frame', 0), rawmask=c.get('rawmask', 0), raw=raw)
        k = ktab.Kernel(0, d['name'], 0, d['fk'], b'', sd['inp'], sd['expw'], cfg)
        try:
            m = runner.setup(k, strict=True, prog=prog)
            m.tokens = True                       # fix pass 1: the wait / token model too (a compiler output must keep its own discipline)
            m.run()
            allw = runner.out_words(m, m.out_words)
        except Exception as e:                      # noqa: BLE001
            return 'seed %d: interpreter %s: %s' % (sd['seed'], type(e).__name__, str(e)[:100])
        exp = sd['expw']
        got = allw[:len(exp)]
        if got != exp:
            bad = [(i, hex(got[i]), hex(exp[i])) for i in range(len(exp)) if got[i] != exp[i]]
            return 'seed %d: %d words differ, first (word, got, expected) %s' % (sd['seed'], len(bad), bad[:3])
        if any(w != SENT for w in allw[len(exp):]):
            return 'seed %d: stray write' % sd['seed']
        if m.violations:
            return 'seed %d: strict violation %s' % (sd['seed'], m.violations[:1])
    return None


def run_range(start: int, count: int, out: str, seeds: int = 8, binary: str = None, flags=()):
    binary = binary or os.path.join(OUT, 'agx3c')
    os.makedirs(out, exist_ok=True)
    r = subprocess.run([binary, 'fuzz7', '--from', str(start), '--count', str(count), '--out', out, '--seeds', str(seeds), *flags], capture_output=True, text=True)
    return r.stdout.splitlines()


def work(args):
    start, count, out, seeds, flags = args
    lines = run_range(start, count, out, seeds, flags=flags)
    res = {'ok': 0, 'refused': collections.Counter(), 'mismatch': [], 'spilled': 0, 'args': 0, 'loops': 0, 'frames': 0, 'max_instr': 0, 'lines': len(lines), 'abort': 0}
    for ln in lines:
        m = re.match(r'(fz7_\d+): (.*)', ln)
        if not m:
            continue
        name, rest = m.groups()
        if not rest.startswith('ok,'):
            if 'S0 pipeline abort' in rest:
                res['abort'] += 1
            res['refused'][fold_reason(re.sub(r'^error: ', '', rest))] += 1
            continue
        res['ok'] += 1
        jp = os.path.join(out, name + '.json')
        mm = re.search(r'spilled (\d+), frame (\d+), args (\d+)', rest)
        sp, fr, ar = (int(x) for x in mm.groups())
        res['spilled'] += sp > 0
        res['args'] += ar > 0
        res['frames'] = max(res['frames'], fr)
        ni = re.search(r'ok, (\d+) instructions', rest)
        res['max_instr'] = max(res['max_instr'], int(ni.group(1)))
        res['loops'] += 'op478' in open(jp[:-5] + '.agx3s').read()
        why = check_one(jp)
        if why:
            res['mismatch'].append((name, why))
        else:
            if not os.environ.get('AGX3C_FUZZ7_KEEP'):
                for ext in ('.json', '.agx3s'):
                    os.unlink(jp[:-5] + ext)
    return res


def run(start, count, out, jobs=8, chunk=50, seeds=8, flags=()):
    tot = {'programs': count, 'ok': 0, 'refused': collections.Counter(), 'mismatch': [], 'spilled': 0, 'args': 0, 'loops': 0, 'frames': 0, 'max_instr': 0, 'abort': 0, 'lines': 0}
    tasks = [(s, min(chunk, start + count - s), os.path.join(out, 'c%d' % s), seeds, tuple(flags)) for s in range(start, start + count, chunk)]
    with cf.ProcessPoolExecutor(jobs) as ex:
        for r in ex.map(work, tasks):
            for k in ('ok', 'spilled', 'args', 'loops', 'abort', 'lines'):
                tot[k] += r[k]
            tot['refused'].update(r['refused'])
            tot['mismatch'] += r['mismatch']
            tot['frames'] = max(tot['frames'], r['frames'])
            tot['max_instr'] = max(tot['max_instr'], r['max_instr'])
    tot['refused_total'] = sum(tot['refused'].values())
    tot['refused'] = dict(tot['refused'].most_common())
    tot['seeds_per_program'] = seeds
    tot['flags'] = list(flags)
    return tot


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--from', dest='start', type=int, default=0)
    ap.add_argument('--count', type=int, default=300)
    ap.add_argument('--jobs', type=int, default=8)
    ap.add_argument('--seeds', type=int, default=8)
    ap.add_argument('--out', default='./scratch/agx3c-scratch-s7/f7')
    ap.add_argument('--report')
    ap.add_argument('--flags', default='', help='extra compiler switches, e.g. "--peephole=all --peephole-unproven=all"')
    a = ap.parse_args()
    t = run(a.start, a.count, a.out, a.jobs, seeds=a.seeds, flags=a.flags.split())
    s = json.dumps(t, indent=1)
    print(s)
    if a.report:
        open(a.report, 'w').write(s + '\n')
    return 1 if t['mismatch'] else 0


if __name__ == '__main__':
    sys.exit(main())

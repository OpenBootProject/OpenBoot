#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 14: run the compiler's program of s14_oracle/divall.hlsl (every constant-division form) in tools/agx3c/interp over 32 edge / random inputs and compare each of
the 16 results per thread with C semantics (truncating division; the listing comes from agx3cov: DIVALL_LST, default /tmp/scratch/dv/divall.lst)."""
import os, random, subprocess, sys
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
lst = os.environ.get('DIVALL_LST', '/tmp/scratch/dv/divall.lst')
random.seed(5)
v = [0, 1, 2, 3, 6, 7, 13, 14, 15, 16, 17, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffff0, 0xfffffff9, 0xfffffffd, 641, 1282, 0xaaaaaaab, 0x55555556]
v += [random.getrandbits(32) for _ in range(32 - len(v))]
S = lambda x: x - (1 << 32) if x >> 31 else x
def tdiv(a, b): q = abs(a) // abs(b); return q if (a < 0) == (b < 0) else -q
def trem(a, b): return a - tdiv(a, b) * b
def ref(u):
    s = S(u)
    r = [u // 16, u % 16, tdiv(s, 16), trem(s, 16), u // 3, u % 3, tdiv(s, 3), trem(s, 3), u // 7, u % 7, tdiv(s, 7), trem(s, 7), u // 14, tdiv(s, -7), trem(s, -16), tdiv(s, 641)]
    return [x & 0xffffffff for x in r]
p = subprocess.run([sys.executable, '-m', 'tools.agx3c.interp', 'text', lst, '--grid', '32', '--local', '32', '--in', ','.join(map(str, v)), '--words', '512'],
                   cwd=ROOT, capture_output=True, text=True)
out = [int(l.split('=')[1], 16) for l in p.stdout.splitlines() if l.startswith('out[')]
bad = 0
for t, u in enumerate(v):
    for k, e in enumerate(ref(u)):
        if out[16 * t + k] != e:
            bad += 1
            if bad < 10: print('thread %d x=%08x result %d: got %08x want %08x' % (t, u, k, out[16 * t + k], e))
print('divconst: %d of %d results differ' % (bad, 16 * len(v)))
sys.exit(1 if bad or len(out) != 512 else 0)

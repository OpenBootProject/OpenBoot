#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 16: the compiler's program of s16_oracle/tgvec.hlsl (threadgroup uint4 / uint2 reads as op13273 / op13249) in tools/agx3c/interp with the threadgroup base word (tgslot), against
the HLSL semantics; the listing must hold one op13273 and one op13249. Needs the dxc of agxoracle (AGXORACLE_DXC) and the native build (AGX3CC, default ./scratch/agx-capgc-build/native/agx3cc)."""
import os, subprocess, sys
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CC = os.environ.get('AGX3CC', './scratch/agx-capgc-build/native/agx3cc')
W = os.environ.get('CT_DIR', '/tmp/scratch/tgvec')
os.makedirs(W, exist_ok=True)
subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', os.path.join(H, 's16_oracle', 'tgvec.hlsl'), '-Fo', W + '/tgvec.dxil'], check=True)
subprocess.run(['env', 'AGX3COV_LIST=' + W + '/tgvec.lst', os.path.join(os.path.dirname(CC), 'agx3cov'), 'cs', W + '/tgvec.dxil'], capture_output=True, text=True, check=True)
txt = open(W + '/tgvec.lst').read()
n4, n2 = txt.count('op13273 '), txt.count('op13249 ')
words = [(k * 2654435761 + 12345) & 0xffffffff for k in range(32)]
cfg = ktab.Cfg(grid=(32, 1, 1), local=(32, 1, 1), tgmem=33 * 16 + 34 * 8, nin=32, nout=32 * 6, nbuf=2, tgslot=1)
m, out = runner.run_kernel(ktab.Kernel(0, 'tgvec', 0, 0, b'', words, [0] * (32 * 6), cfg), prog=textasm.load(txt))
M = 0xffffffff
A = [(v, (v + 1) & M, (v * 3) & M, v ^ 0x55) for v in words] + [(1, 2, 3, 4)]
B = [(5, 6)] + [((v * 7) & M, g) for g, v in enumerate(words)]
bad = 0
for g in range(32):
    want = list(A[g + 1]) + list(B[g])
    got = out[6 * g: 6 * g + 6]
    if got != want:
        bad += 1
        if bad < 4: print('lane %d got %s want %s' % (g, [hex(x) for x in got], [hex(x) for x in want]))
print('tgvec: %d of 32 lanes differ (op13273 x %d, op13249 x %d)' % (bad, n4, n2))
sys.exit(1 if bad or not n4 or not n2 else 0)

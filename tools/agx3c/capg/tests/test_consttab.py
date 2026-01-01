#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 15: the constant-data buffer. Compiles s15_oracle/consttab.hlsl (a 16 x float4 table read with a dynamic index, a 3-entry table that stays a select chain) with agx3cc,
runs the program in tools/agx3c/interp with the compiler's const_data in the binding-class-6 slot (pointer-table slot 2 = U4/8) and compares every output word with the HLSL semantics.
Needs the dxc of agxoracle (AGXORACLE_DXC) and the native build (AGX3CC, default ./scratch/agx-capgc-build/native/agx3cc)."""
import os, random, subprocess, sys, struct
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CC = os.environ.get('AGX3CC', './scratch/agx-capgc-build/native/agx3cc')
W = os.environ.get('CT_DIR', '/tmp/scratch/ct')
os.makedirs(W, exist_ok=True)
subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', os.path.join(H, 's15_oracle', 'consttab.hlsl'), '-Fo', W + '/consttab.dxil'], check=True)
p = subprocess.run([CC, '--stage', 'cs', '--compact-slots', '-o', W + '/o', W + '/consttab.dxil'], capture_output=True, text=True, check=True)
info = dict(l.split(' ', 1) for l in p.stdout.splitlines() if ' ' in l)
cdata = [int(x, 16) for x in info['const_data'].split()]
slot = [l for l in p.stdout.splitlines() if l.startswith('binding cls 6')][0].split()[-1]
assert slot == '2', slot
lst = subprocess.run(['env', 'AGX3COV_LIST=' + W + '/consttab.lst', 'AGX3COV_OUT=' + W + '/consttab.bin', os.path.join(os.path.dirname(CC), 'agx3cov'), 'cs', W + '/consttab.dxil'],
                     capture_output=True, text=True, check=True)
prog = textasm.load(open(W + '/consttab.lst').read())
random.seed(15)
v = [0, 1, 2, 3, 15, 16, 17, 31, 0xffffffff, 0x80000000] + [random.getrandbits(32) for _ in range(22)]
cfg = ktab.Cfg(grid=(32, 1, 1), local=(32, 1, 1), tgmem=0, nin=32, nout=32 * 5, nbuf=3, xin={2: cdata + [0] * (0x800 - len(cdata))}, slot_off={2: 0x8000})
k = ktab.Kernel(0, 'consttab', 0, 0, b'', v, [0] * (32 * 5), cfg)
m, out = runner.run_kernel(k, prog=prog)
Wt = [(0.0, 1.0, 2.0, 3.0), (0.5, 1.5, 2.5, 3.5), (-1.0, -2.0, -3.0, -4.0), (0.25, 0.125, 0.0625, 0.03125)] + [(10.0 + i, 20.0 + i, 30.0 + i, 40.0 + i) for i in range(10)] + \
     [(100.0, 200.0, 300.0, 400.0), (-0.5, -0.25, 7.0, 9.0)]
S = [7, 11, 13]
f2b = lambda x: struct.unpack('<I', struct.pack('<f', x))[0]
bad = 0
for t, u in enumerate(v):
    want = [f2b(x) for x in Wt[u & 15]] + [S[u % 3]]
    got = out[5 * t: 5 * t + 5]
    if got != want:
        bad += 1
        if bad < 5: print('thread %d u=%08x got %s want %s' % (t, u, [hex(x) for x in got], [hex(x) for x in want]))
print('consttab: %d of %d threads differ (const_words %s)' % (bad, len(v), info['const_words']))
sys.exit(1 if bad else 0)

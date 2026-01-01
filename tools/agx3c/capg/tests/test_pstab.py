#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 16: the pixel constant-data buffer. Compiles s16_oracle/pstab.hlsl (four float[16] tables after dxc's scalarisation, one dynamic index, CBV b0) twice with agx3cov: with the
constant-data buffer (binding class 6 at pixel CBV slot b1 = U6/8, the words from agx3cc's const_data) and with AGX3C_NO_CONSTBUF=1 (select chains); runs both listings in the fragment
interpreter (interp/frag.py) over 32 pixels and compares the stored rgba8 words with each other and with W[i] packed to unorm8.
Needs the dxc of agxoracle (AGXORACLE_DXC) and the native build (AGX3CC, default ./scratch/agx-capgc-build/native/agx3cc)."""
import os, subprocess, sys, struct
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import frag, fp, textasm
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CC = os.environ.get('AGX3CC', './scratch/agx-capgc-build/native/agx3cc')
COV = os.path.join(os.path.dirname(CC), 'agx3cov')
W = os.environ.get('CT_DIR', '/tmp/scratch/pstab')
os.makedirs(W, exist_ok=True)
subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', os.path.join(H, 's16_oracle', 'pstab.hlsl'), '-Fo', W + '/pstab.dxil'], check=True)
p = subprocess.run([CC, '--stage', 'ps', '-o', W + '/o', W + '/pstab.dxil'], capture_output=True, text=True, check=True)
info = dict(l.split(' ', 1) for l in p.stdout.splitlines() if ' ' in l)
cdata = [int(x, 16) for x in info['const_data'].split()]
b6 = [l for l in p.stdout.splitlines() if l.startswith('binding cls 6')]
assert b6 and b6[0].split()[-1] == '3' and b6[0].split()[-3] == '1', b6      # pixel CBV b1 = buffer slot 3 = U6/8
def listing(env):
    subprocess.run(['env'] + env + ['AGX3COV_LIST=' + W + '/l.lst', COV, 'ps', W + '/pstab.dxil'], capture_output=True, text=True, check=True)
    return open(W + '/l.lst').read().splitlines()
lb, lc = listing([]), listing(['AGX3C_NO_CONSTBUF=1'])
assert any('U6/8' in l for l in lb) and not any('U6/8' in l for l in lc)
CB0, CD = 0x10000, 0x20000
scale = 1.0
def run(lines):
    prog = textasm.load(lines)
    n = 32
    uv = [(k + 0.5) / 32.0 for k in range(n)]                 # frac(uv * 1) * 16 = k / 2 + 0.25 -> index k // 2
    m = frag.FragMachine(prog, list(range(n)), [0] * n, [fp.f2b(1.0)] * n, {1: [fp.f2b(x) for x in uv], 2: [fp.f2b(0.0)] * n}, None,
                         {4: CB0, 5: 0, 6: CD, 7: 0}, True)
    m.mem.map(CB0, 0x100)[0:8] = struct.pack('<ff', scale, scale)
    m.mem.map(CD, 0x400)[0:4 * len(cdata)] = b''.join(struct.pack('<I', w) for w in cdata)
    m.run()
    return [m.words[l].get(0, m.colour[l]) for l in range(n)], uv
WT = [struct.unpack('<4I', struct.pack('<4f', *x)) for x in [
  (0.0, 1.0, 0.5, 0.25), (0.0625, 0.125, 0.1875, 0.25), (0.3125, 0.375, 0.4375, 0.5), (0.5625, 0.625, 0.6875, 0.75),
  (0.8125, 0.875, 0.9375, 1.0), (1.0, 0.0, 0.0, 1.0), (0.0, 1.0, 0.0, 1.0), (0.0, 0.0, 1.0, 1.0),
  (0.25, 0.5, 0.75, 1.0), (0.75, 0.5, 0.25, 0.0), (0.1, 0.2, 0.3, 0.4), (0.9, 0.8, 0.7, 0.6),
  (0.33, 0.66, 0.99, 0.5), (0.125, 0.25, 0.375, 0.5), (0.625, 0.75, 0.875, 1.0), (0.05, 0.15, 0.25, 0.35)]]
def pack(t):
    return sum(frag.unorm8(c) << (8 * k) for k, c in enumerate(t))
gb, uv = run(lb)
gc, _ = run(lc)
bad = 0
for l in range(32):
    want = pack(WT[int((uv[l] * scale % 1.0) * 16.0)])
    if gb[l] != want or gc[l] != want:
        bad += 1
        if bad < 5: print('pixel %d buffer %s chain %s want %08x' % (l, gb[l] if gb[l] is None else '%08x' % gb[l], gc[l] if gc[l] is None else '%08x' % gc[l], want))
print('pstab: %d of 32 pixels differ (const_words %s, %d vs %d instructions)' % (bad, info['const_words'], len(lb), len(lc)))
sys.exit(1 if bad else 0)

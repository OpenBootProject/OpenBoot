#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 17: the compiler's program of s17_oracle/tgatom2.hlsl (threadgroup InterlockedMin / Max / And / Xor without a result = op12636 codes 4 / 5 / 6 / 7 / 8 / a, and InterlockedAdd /
Max / Or / Exchange WITH a result = op12668 codes 0 / 6 / 9 / 2; colliding lanes) in tools/agx3c/interp with the threadgroup base word (tgslot), against a Python model. The returned old
values of colliding lanes depend on the order the lanes are served in: the model serves them in lane order like the interpreter (the hardware order is not known), and the test checks the
final memory independently of that order. Needs dxc (AGXORACLE_DXC) and the native build (AGX3CC)."""
import os, subprocess, sys
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
DXC = os.environ.get('AGXORACLE_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CC = os.environ.get('AGX3CC', './scratch/agx-c20-build/native/agx3cc')
W = os.environ.get('CT_DIR', '/tmp/scratch/tgatom2')
os.makedirs(W, exist_ok=True)
subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', os.path.join(H, 's17_oracle', 'tgatom2.hlsl'), '-Fo', W + '/t.dxil'], check=True)
subprocess.run(['env', 'AGX3COV_LIST=' + W + '/t.lst', os.path.join(os.path.dirname(CC), 'agx3cov'), 'cs', W + '/t.dxil'], capture_output=True, text=True, check=True)
txt = open(W + '/t.lst').read()
need = {'op12636 ': 6, 'op12668 ': 4}
M = 0xffffffff
words = [((k * 2654435761) >> 7) & 0x3fff for k in range(64)]
cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), tgmem=320, nin=64, nout=144, nbuf=2, tgslot=1)
m, out = runner.run_kernel(ktab.Kernel(0, 'tgatom2', 0, 0, b'', words, [0] * 144, cfg), prog=textasm.load(txt))
s32 = lambda x: x - (1 << 32) if x & 0x80000000 else x
h = [(M if g & 1 else 0) for g in range(64)]
hs = [0] * 16
ret = [0] * 64
# two simdgroups (lanes 0..31, then 32..63); within one, all lanes of an instruction (in lane order) before the next instruction
for sg in (range(0, 32), range(32, 64)):
    for g in sg:
        v = words[g]; j = v & 7; h[j] = min(h[j], v)
    for g in sg:
        v = words[g]; j = v & 7; h[8 + j] = max(h[8 + j], v)
    for g in sg:
        v = words[g]; j = v & 7; h[17 + 2 * j] &= v | 0x10000
    for g in sg:
        v = words[g]; j = v & 7; h[32 + j] ^= v
    for g in sg:
        v = words[g]; j = v & 7; hs[j] = min(hs[j], v - 12)
    for g in sg:
        v = words[g]; j = v & 7; hs[8 + j] = max(hs[8 + j], v - 12)
    a = {}; b = {}; c = {}; d = {}
    for g in sg:
        v = words[g]; j = v & 7; a[g] = h[40 + j]; h[40 + j] = (h[40 + j] + 1) & M
    for g in sg:
        v = words[g]; j = v & 7; b[g] = h[48 + j]; h[48 + j] = max(h[48 + j], v)
    for g in sg:
        v = words[g]; j = v & 7; c[g] = h[56 + (j & 3)]; h[56 + (j & 3)] |= 1 << (g & 31)
    for g in sg:
        v = words[g]; j = v & 7; d[g] = h[60 + (j & 3)]; h[60 + (j & 3)] = g
    for g in sg:
        ret[g] = (a[g] ^ ((b[g] << 8) & M) ^ (c[g] >> 3) ^ ((d[g] << 20) & M)) & M
exp = h + ret + [x & M for x in hs]
# order-independent words: everything but the exchange targets h[60..63] and the returned values
fixed = [k for k in range(144) if not (60 <= k < 64 or 64 <= k < 128)]
bad = [k for k in fixed if out[k] != exp[k]]
bad_ret = [k for k in range(64, 128) if out[k] != exp[k]]
for k in bad[:10] + bad_ret[:10]:
    print('word %d: got %08x want %08x' % (k, out[k], exp[k]))
cnt_ok = all(txt.count(k) >= n for k, n in need.items())
print('tgatom2: %d of %d order-independent words differ, %d of 64 lane-order results differ; ids %s' % (len(bad), len(fixed), len(bad_ret), 'ok' if cnt_ok else 'MISSING'))
sys.exit(1 if bad or bad_ret or not cnt_ok else 0)

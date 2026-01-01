#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""INTEGRATION 020: a pixel program with a loop (gpubench ps_alu shape, hlsl_loop_ps.hlsl). Compiles it with agx3cov and checks
  1. pixwait #1 #0x200 (op14764) comes before the first control-flow instruction (Apple's rule in all 637 gpudb fragment programs; ours had it behind the loop and the
     program hung the M5, M2-PREP 63);
  2. the program runs in the fragment interpreter (tools/agx3c/interp/frag.py) with the CBV trip count at b0 + 80 (U4/8 = b0, agx3_binding.h), terminates for
     n = 0, 1, 7, 128 and -3, and gives the CPU result of the HLSL within 2 unorm8 steps.
Needs dxc (DXC) and the native build (AGX3_OUT with agx3cov)."""
import math, os, struct, subprocess, sys, tempfile
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
# INTEGRATION.md 041: AGX3C_NEST_APPLE is default on, its programs are for the counter model of the execution mask (CAPTURE-G-COMPILER.md 18); the stack model only for the =0 depth numbering
if os.environ.get('AGX3C_NEST_APPLE') != '0':
    os.environ['AGX3_INTERP_CF'] = 'counter'
from tools.agx3c.interp import frag, textasm
OUT = os.environ.get('AGX3_OUT', './scratch/agx-c18-build/native')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
W = tempfile.mkdtemp()
f2b = lambda x: struct.unpack('<I', struct.pack('<f', x))[0]

subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', os.path.join(H, 'hlsl_loop_ps.hlsl'), '-Fo', W + '/p.dxil'], check=True, capture_output=True)
r = subprocess.run(['env', 'AGX3COV_LIST=' + W + '/p.lst', 'AGX3COV_OUT=' + W + '/p.bin', OUT + '/agx3cov', 'ps', W + '/p.dxil'], capture_output=True, text=True)
assert r.stdout.startswith('PASS'), r.stdout + r.stderr
lines = open(W + '/p.lst').read().splitlines()
bad = 0

ops = [l.split()[0] for l in lines if l.strip() and not l.rstrip().endswith(':')]
pw1 = [i for i, l in enumerate(lines) if l.startswith('op14764 #0x0, #0x1, #0x200')]
cf = [i for i, l in enumerate(lines) if l.split()[:1] and l.split()[0] in ('op602', 'op603', 'op478', 'op482', 'op599', 'op598', 'op595', 'op597')]
if len(pw1) != 1 or not cf or pw1[0] > cf[0]:
    print('FAIL pixwait #1 #0x200 at %s, first control flow at %s' % (pw1, cf[:1]))
    bad += 1

prog = textasm.load(lines)


def cpu(u, v, n):
    a, b = u, v
    for k in range(n):
        a = a * 0.97 + math.sin(b + k * 0.05) * 0.03
        b = b * 0.97 + math.cos(a + k * 0.07) * 0.03
    return [min(max(a * 2, 0), 1), min(max(b * 2, 0), 1), 0.5, 1.0]


px = list(range(8))
us = [0.05 + 0.11 * i for i in px]
vs = [0.9 - 0.1 * i for i in px]
for n in (0, 1, 7, 128, -3):
    m = frag.FragMachine(prog, px, [0] * 8, None, {1: [f2b(x) for x in us], 2: [f2b(x) for x in vs]}, None, None, False, None, None)
    cb = m.mem.map(0x10000, 256)
    cb[80:84] = struct.pack('<f', float(n))
    m.U[4], m.U[5] = 0x10000, 0
    m.run()
    steps = max(sg.steps for sg in m.simds_done)
    for l in px:
        want = [round(c * 255) for c in cpu(us[l], vs[l], max(n, 0))]
        got = list(frag.unpack_rgba8(m.colour[l]))
        if any(abs(a - b) > 2 for a, b in zip(got, want)):
            print('FAIL n=%d pixel %d got %s want %s' % (n, l, got, want))
            bad += 1
    print('n=%d: %d instructions executed, pixel 0 %s' % (n, steps, list(frag.unpack_rgba8(m.colour[0]))))
print('%d failures' % bad)
sys.exit(1 if bad else 0)

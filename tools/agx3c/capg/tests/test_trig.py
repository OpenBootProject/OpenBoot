#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""INTEGRATION 016.1: sin / cos. Compiles hlsl_sincos_cs.hlsl (o[i] = sin(a[i]), o[i + 64] = cos(a[i])) with agx3cc, runs the program in tools/agx3c/interp and checks
  1. the 64 inputs of capture c_f32_math1 (agxcap-m5-2026-11-19) against the M5's own sin / cos results of Apple's program: at most 2 ulp (the op3968 model is fitted on them);
  2. a sweep over [-100 pi, 100 pi] (the D3D range: absolute error <= 0.0008) against math.sin / math.cos: absolute error <= 2e-6;
  3. edge cases: +-0, tiny / denormal (sin x = x, cos = 1), +-pi/2, +-pi, quadrant boundaries, large finite (> 2^22 pi/2 gives 0), inf and NaN (0, as Apple's program).
Needs dxc (DXC) and the native build (AGX3_OUT with agx3cc and agx3cov)."""
import math, os, struct, subprocess, sys, tempfile
H = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(H, '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
OUT = os.environ.get('AGX3_OUT', './scratch/agx-c17-build/native')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
CAP = os.environ.get('TRIG_CAPTURE', './scratch/agxcap-m5-2026-11-19/scenes/c_f32_math1')
W = tempfile.mkdtemp()
f2b = lambda x: struct.unpack('<I', struct.pack('<f', x))[0]
b2f = lambda b: struct.unpack('<f', struct.pack('<I', b & 0xffffffff))[0]

subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', os.path.join(H, 'hlsl_sincos_cs.hlsl'), '-Fo', W + '/sc.dxil'], check=True)
subprocess.run(['env', 'AGX3COV_LIST=' + W + '/sc.lst', 'AGX3COV_OUT=' + W + '/sc.bin', OUT + '/agx3cov', 'cs', W + '/sc.dxil'], check=True, capture_output=True)
prog = textasm.load(open(W + '/sc.lst').read())


def run(xs):
    """64 inputs per dispatch -> (sin, cos) words"""
    res = []
    for i in range(0, len(xs), 64):
        v = [f2b(x) if isinstance(x, float) else x for x in xs[i:i + 64]]
        v += [0] * (64 - len(v))
        cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), tgmem=0, nin=64, nout=128)
        m, out = runner.run_kernel(ktab.Kernel(0, 'sincos', 0, 0, b'', v, [0] * 128, cfg), prog=prog)
        res += [(out[t], out[t + 64]) for t in range(min(64, len(xs) - i))]
    return res


def ulp(a, b):
    sa = a if a < 0x80000000 else 0x80000000 - a        # ordered integer line of the floats
    sb = b if b < 0x80000000 else 0x80000000 - b
    return abs(sa - sb)


bad = 0
# 1. the M5's own results
if os.path.exists(CAP + '/in-b0.bin'):
    xin = list(struct.unpack('256I', open(CAP + '/in-b0.bin', 'rb').read()))[:64]
    hw = struct.unpack('1024I', open(CAP + '/out-b1.bin', 'rb').read())
    got = run(xin)
    worst = 0
    for t in range(64):
        for j, (g, h) in enumerate(zip(got[t], (hw[t * 16 + 4], hw[t * 16 + 5]))):
            d = ulp(g, h)
            worst = max(worst, d)
            if d > 2:
                bad += 1
                print('capture t=%d x=%r %s: got %08x M5 %08x (%d ulp)' % (t, b2f(xin[t]), 'sc'[j], g, h, d))
    print('capture: 128 values, worst %d ulp against the M5' % worst)
else:
    print('capture: SKIP (no %s)' % CAP)

# 2. the D3D range
xs = [-100 * math.pi + i * (200 * math.pi / 4095) for i in range(4096)]
xs = [b2f(f2b(x)) for x in xs]
got = run(xs)
worst = 0.0
for x, (s, c) in zip(xs, got):
    e = max(abs(b2f(s) - math.sin(x)), abs(b2f(c) - math.cos(x)))
    worst = max(worst, e)
    if e > 2e-6:
        bad += 1
        if bad < 10: print('range x=%r sin %r cos %r (error %g)' % (x, b2f(s), b2f(c), e))
print('range [-100 pi, 100 pi]: 4096 points, worst absolute error %.3g' % worst)

# 3. edge cases: (input word, sin word or None = NaN, cos word or None, tolerance in ulp)
P2 = b2f(f2b(math.pi / 2)); P = b2f(f2b(math.pi))
E = [(0x00000000, 0x00000000, 0x3f800000, 0), (0x80000000, 0x80000000, 0x3f800000, 0),
     (0x00000001, 0x00000001, 0x3f800000, 0), (0x80400000, 0x80400000, 0x3f800000, 0),            # denormals: sin x = x (the |x| < 2^-12 select), cos = 1
     (f2b(1e-5), f2b(1e-5), 0x3f800000, 0), (f2b(2.0 ** -13), f2b(2.0 ** -13), 0x3f800000, 0),
     (f2b(P2), f2b(1.0), f2b(math.cos(P2)), 2), (f2b(-P2), f2b(-1.0), f2b(math.cos(P2)), 2),
     (f2b(P), f2b(math.sin(P)), f2b(-1.0), 2), (f2b(-P), f2b(-math.sin(P)), f2b(-1.0), 2),
     (f2b(3 * P2), f2b(-1.0), None, -1), (f2b(1000.0), f2b(math.sin(1000.0)), f2b(math.cos(1000.0)), 4),
     (f2b(6.5e6), f2b(math.sin(6.5e6)), f2b(math.cos(6.5e6)), -1),                               # still in the window: plausible values only
     (f2b(1e7), 0, 0, 0), (f2b(-3e38), 0, 0, 0),                                                # beyond 2^22 pi/2: 0 (k does not fit the magic window)
     (0x7f800000, 0, 0, 0), (0xff800000, 0, 0, 0), (0x7fc00000, 0, 0, 0)]                     # Apple's op10606 cc 6: inf and NaN give 0
got = run([e[0] for e in E])
for (x, ws, wc, tol), (s, c) in zip(E, got):
    for name, w, g in (('sin', ws, s), ('cos', wc, c)):
        if w is None and tol >= 0:
            ok = (g & 0x7f800000) == 0x7f800000 and (g & 0x7fffff) != 0
        elif w is None or tol < 0:
            ok = abs(b2f(g)) <= 1.0
        elif tol == 0:
            ok = g == w
        else:
            ok = ulp(g, w) <= tol
        if not ok:
            bad += 1
            print('edge x=%08x (%r) %s got %08x (%r) want %s' % (x, b2f(x), name, g, b2f(g), '%08x' % w if w is not None else 'NaN'))
print('edges: %d inputs' % len(E))
print('trig: %d failures' % bad)
sys.exit(1 if bad else 0)

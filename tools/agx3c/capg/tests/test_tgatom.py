#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""section 14: the compiler's program of s14_oracle/tgatom.hlsl (per-lane threadgroup InterlockedAdd / InterlockedOr, op12636, colliding lanes) in tools/agx3c/interp with the
threadgroup base word of agx3_binding.h (the kernel table's tgslot: pointer-table qword nbuf = 0), against a Python histogram. Listing: TGATOM_LST (default /tmp/scratch/dv/tgatom.lst)."""
import os, sys
ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..'))
sys.path.insert(0, ROOT)
from tools.agx3c.interp import ktab, runner, textasm
lst = os.environ.get('TGATOM_LST', '/tmp/scratch/dv/tgatom.lst')
words = [(i * 37 + 5) % 23 for i in range(64)]
cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), tgmem=128, nin=64, nout=32, nbuf=2, tgslot=1)
m, out = runner.run_kernel(ktab.Kernel(0, 'tgatom', 0, 0, b'', words, [0] * 32, cfg), prog=textasm.load(open(lst).read()))
exp = [0] * 32
for g, v in enumerate(words):
    exp[v & 15] += 1
    exp[16 + (v & 15)] |= 1 << (g & 31)
bad = sum(1 for k in range(32) if out[k] != exp[k])
for k in range(32):
    if out[k] != exp[k]: print('word %d: got %08x want %08x' % (k, out[k], exp[k]))
print('tgatom: %d of 32 words differ' % bad)
sys.exit(1 if bad else 0)

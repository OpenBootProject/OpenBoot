# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Test helpers: run a text program (textasm) on the interpreter with small buffers."""
from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.interp.machine import Machine  # noqa: F401

HEAD = ['rld r1, sr23']                      # r1 = thread position in grid x
STORE = ['stdev.10 [u2 + r1], r0']           # out[tid] = r0
SENT = ktab.SENTINEL


def run(lines, inp=None, grid=(32, 1, 1), local=(32, 1, 1), tgmem=0, nout=None, strict=False, trace=None, nbuf=2, xin=None):
    """-> (machine, out words). Buffer slot 0 = in (64 words, default 0..63), slot 1 = out (sentinel filled)"""
    prog = textasm.load(lines)
    words = list(inp) if inp is not None else list(range(64))
    words = (words + [0] * 64)[:max(64, len(words))]
    nout = nout or grid[0] * grid[1] * grid[2]
    cfg = ktab.Cfg(grid=grid, local=local, tgmem=tgmem, nin=len(words), nout=nout, nbuf=nbuf)
    k = ktab.Kernel(0, 'test', 0, 0, b'', words, [0] * nout, cfg)
    m, out = runner.run_kernel(k, strict=strict, trace=trace, prog=prog)
    return m, out[:nout]


def run_out(lines, **kw):
    return run(lines, **kw)[1]


def f(x):
    import struct
    return struct.unpack('<I', struct.pack('<f', x))[0]


def unf(b):
    import struct
    return struct.unpack('<f', struct.pack('<I', b & 0xffffffff))[0]

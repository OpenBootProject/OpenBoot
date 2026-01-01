# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Run a kernel of the project's kernel table (or any code + buffers) on the interpreter and compare with the expected words."""
from . import ktab
from .machine import Machine
from . import ops  # noqa: F401  (registers the instruction semantics)

BASE = 0x10000030000          # the macOS out buffer VA of the captures: any VA works, the state block reaches buffers through the pointer table only
AREA = 0x20000


def setup(k, strict=False, trace=None, prog=None):
    """-> Machine with the kernel's buffers and uniforms (the pointer table, loaded into u0.. as the state block does)"""
    c = k.cfg
    grid, local = (c.grid, c.local) if c else ((64, 1, 1), (64, 1, 1))
    m = Machine(prog if prog is not None else k.code, grid, local, tgmem=c.tgmem if c else 0, strict=strict, trace=trace, frame=getattr(c, 'frame', 0) if c else 0)
    area = m.mem.map(BASE, AREA)
    if c:
        for i in range(ktab.X_WORDS):
            w = c.init[i] if i < c.ninit and c.init else ktab.SENTINEL
            area[4 * i:4 * i + 4] = w.to_bytes(4, 'little')
        for i in range(c.nin):
            area[ktab.X_IN + 4 * i:ktab.X_IN + 4 * i + 4] = k.inp[i].to_bytes(4, 'little')
        for s in range(2, c.nbuf):
            if s in c.xin:
                for i, w in enumerate(c.xin[s]):         # S6: the whole slot, any length (it was 64 words)
                    o = c.slot_off[s] + 4 * i
                    area[o:o + 4] = w.to_bytes(4, 'little')
        ptr = {0: BASE + ktab.X_IN, 1: BASE}
        for s in range(2, c.nbuf):
            ptr[s] = c.raw[s] & (2 ** 64 - 1) if c.rawmask >> s & 1 else BASE + c.slot_off[s]     # S6: a raw slot carries its value verbatim (ktabx agx_ktab_slot_qword)
        if c.tgslot:
            ptr[c.nbuf] = 0
        nwords = ktab.X_WORDS
    else:
        for i in range(ktab.KERNEL_WORDS):
            area[4 * i:4 * i + 4] = ktab.SENTINEL.to_bytes(4, 'little')
        for i in range(64):
            o = ktab.KERNEL_IN_OFF + 4 * i
            area[o:o + 4] = k.inp[i].to_bytes(4, 'little')
        ptr = {0: BASE + ktab.KERNEL_IN_OFF, 1: BASE}
        nwords = ktab.KERNEL_WORDS
    for s, v in ptr.items():
        m.U[2 * s] = v & 0xffffffff
        m.U[2 * s + 1] = v >> 32
    m.out_words = nwords
    m.area = area
    return m


def out_words(m, n):
    return [int.from_bytes(m.area[4 * i:4 * i + 4], 'little') for i in range(n)]


def run_kernel(k, strict=False, trace=None, prog=None):
    m = setup(k, strict, trace, prog)
    m.run()
    return m, out_words(m, m.out_words)


def ulp_dist(a, b):
    ka = -(a & 0x7fffffff) if a >> 31 else a
    kb = -(b & 0x7fffffff) if b >> 31 else b
    return abs(ka - kb)


def compare(k, got):
    """-> (n_wrong, first wrong [(i, got, expected)], n_stray): the verdict of agx_ktab_check; fk kernels also accept 1 ulp (and any NaN for a NaN)"""
    n = k.nout
    wrong, first = 0, []
    for i in range(n):
        g, x = got[i], k.exp[i]
        ok = g == x
        if not ok and k.fk:
            nan = lambda v: (v & 0x7f800000) == 0x7f800000 and (v & 0x7fffff)
            ok = (nan(g) and nan(x)) or (not nan(g) and not nan(x) and ulp_dist(g, x) <= 1)
        if not ok:
            wrong += 1
            if len(first) < 4:
                first.append((i, g, x))
    stray = sum(1 for i in range(n, len(got)) if got[i] != ktab.SENTINEL)
    return wrong, first, stray

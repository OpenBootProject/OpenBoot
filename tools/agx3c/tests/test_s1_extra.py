# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The extra straight-line kernels x01..x05 built by the driver (be/agx3c_extra.c): paths of the instruction selection that k01..k07
do not reach (all integer ops, all six compares and bool logic, the address forms, thread id y/z, workgroup id, fneg/fabs folds,
f2u32, store offsets that fold into the index). Not hardware kernels. References are computed here in Python
(exact float32 emulation: f64 results of f32 add / mul are exactly rounded back, no double-rounding issue)."""
import random
import struct

import pytest

from test_s1_common import SCRATCH, agx3c_bin, run_bin  # noqa: F401
from tools.agx3c.interp import ktab, lastuse, runner, textasm

M = 0xffffffff
SPECIAL = [0, 1, 2, 3, 4, 5, 6, 7, 8, 31, 32, 33, 0xffffffff, 0x7fffffff, 0x80000000, 0x80000001, 0x00010000, 0xffff0000,
           0x4b800000, 0x01000001, 0x00ffffff, 0x3f800000, 0xbf800000]


def s32(x):
    return x - (1 << 32) if x >> 31 else x


def f32(v):
    return struct.unpack('<f', struct.pack('<f', v))[0]


def bits(v):
    return struct.unpack('<I', struct.pack('<f', v))[0]


def fl(b):
    return struct.unpack('<f', struct.pack('<I', b))[0]


def word(rng):
    r = rng.random()
    if r < 0.4:
        return rng.randrange(1 << 32)
    if r < 0.7:
        return rng.choice(SPECIAL)
    return rng.randrange(0, 40)


def x01(a_, c_):
    out = [0] * 320
    for i in range(64):
        a, b = a_[i], a_[i + 1]
        out[i] = ((a - b) ^ (~a)) & M
        out[64 + i] = ((-b) + (a & b)) & M
        out[128 + i] = ((a | 0x0f0f0f0f) ^ (a + 77)) & M
        out[192 + i] = (a + b * 3) & M
        out[256 + i] = (a * b) & M
    return out


def x02(a_, c_):
    out = [0] * 192
    for i in range(64):
        a, c = a_[i], c_[i]
        eq, ne, slt, sge, ult, uge = a == c, a != c, s32(a) < s32(c), s32(a) >= s32(c), a < c, a >= c
        out[i] = (eq + 2 * ne + 4 * slt + 8 * sge + 16 * ult + 32 * uge) & M
        out[64 + i] = 111 if (ult and slt) else (222 if a != c else 333)
        z = ult != (a == 0)
        out[128 + i] = int(z or c != 5) + int(not z)
    return out


def x03(a_, c_):
    out = [0] * 192
    for i in range(64):
        c = c_[i]
        out[i] = a_[i + 8] ^ a_[3]
        out[64 + i] = a_[c & 7]
        out[128 + i] = a_[(c & 28) >> 2]
    return out


def x04(a_, c_):
    return list(range(64)) + list(range(64)) + [9] * 64


def x05(a_, c_):
    out = [0] * 448
    m = f32(0.001)
    for i in range(64):
        x, y = f32(float(s32(a_[i]))), f32(float(c_[i]))
        out[i] = bits(f32(x - y))
        out[64 + i] = bits(f32(-x + y))
        out[128 + i] = bits(abs(f32(x * -y)))
        out[192 + i] = int(abs(f32(x * m))) & M
        out[256 + i] = bits(min(x, y))
        out[320 + i] = bits(-x)
        out[384 + i] = bits(f32(y + -x))
    return out


EXTRAS = {"x01": (x01, 2), "x02": (x02, 3), "x03": (x03, 3), "x04": (x04, 2), "x05": (x05, 3)}


def listing(binary, name):
    r = run_bin(binary, "extra", name, "--out", SCRATCH)
    assert r.returncode == 0, r.stdout + r.stderr
    return (SCRATCH / (name + ".agx3s")).read_text()


@pytest.mark.parametrize("name", sorted(EXTRAS))
def test_extra_kernel_matches_python_reference(agx3c_bin, name):
    ref, nbuf = EXTRAS[name]
    text = listing(agx3c_bin, name)
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    r = run_bin(agx3c_bin, "validate", SCRATCH / (name + ".agx3s"), "--waits")
    assert r.returncode == 0, r.stderr
    for seed in range(40):
        rng = random.Random(1000 * int(name[1:]) + seed)
        a = [word(rng) for _ in range(72)]
        c = [word(rng) for _ in range(64)]
        exp = ref(a, c)
        cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), nbuf=nbuf, nin=72, nout=len(exp),
                       slot_off={2: 24576} if nbuf > 2 else {}, xin={2: c} if nbuf > 2 else {})
        k = ktab.Kernel(0, name, 0, 0, b"", a, exp, cfg)
        m, out = runner.run_kernel(k, strict=True, prog=prog)
        bad = [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]]
        assert not bad, "%s seed %d: %s" % (name, seed, bad[:4])
        assert not m.violations, m.violations[:2]
        assert all(w == ktab.SENTINEL for w in out[len(exp):])


def test_extra_unknown_is_an_error(agx3c_bin):
    assert run_bin(agx3c_bin, "extra", "x99").returncode == 2


def test_unsupported_constructs_are_rejected_with_a_message(agx3c_bin):
    """NIR the back end must refuse (design: emit nothing, error "unsupported: ..."): float compare, imin, frcp, indirect buffer index,
    an access that is not 4-byte aligned, and 130 values (trivial RA limit R125: clean failure, not a crash). Since S5 the four refusals
    `a bool selected by bcsel`, `vec4 load`, `local id` and `barrier` are supported (kernels k22, k14, k20, k15): the list is six long"""
    r = run_bin(agx3c_bin, "unsupported")
    assert r.returncode == 0, r.stderr
    rows = [[f.strip() for f in l.split("|")] for l in r.stdout.splitlines()]
    assert len(rows) == 6
    for name, expected, actual in rows:
        assert expected in actual, "%s: %s" % (name, actual)
        assert actual != "COMPILED" and "PIPELINE" not in actual
        assert actual.startswith("unsupported: ") or name == "u_pressure"

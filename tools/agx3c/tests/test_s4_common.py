# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the S4 tests (the register allocator; design D5 / D7 stage S4).

Products go to ./scratch/agx3c-scratch-s4/ (never /tmp), the binaries to $OUT (./scratch/agx3c-build/agx3c).
Everything here needs the Mesa build (build-mesa.sh); without it the tests skip with the reason.
"""
import json
import os
import re
import subprocess
from pathlib import Path

import pytest

from test_s1_common import (ENV, MESA_BUILD, NSEEDS, OUT, ROOT, agx3c_bin, need_mesa, run_bin, s0dump)  # noqa: F401
from tools.agx3c.interp import ktab, runner

SCRATCH = Path(os.environ.get("AGX3C_S4_SCRATCH", "./scratch/agx3c-scratch-s4")) / "pytest"
K_S1 = ["k%02d" % i for i in range(1, 8)]
K_CF = ["k08", "k09", "k10", "k11"]
K_ALL = K_S1 + K_CF
X_S1 = ["x%02d" % i for i in range(1, 6)]          # `agx3c extra`
X_CF = ["x%02d" % i for i in range(6, 15)]         # `agx3c extra-cf`
POLICIES = ["compact", "corpus"]
_cache = {}


def policy_flags(policy):
    return ["--ra-policy=" + policy]


def tag_of(flags):
    return "plain" if not flags else re.sub(r"[^A-Za-z0-9_.-]", "_", "_".join(flags))


def compile_any(binary, cmd, name, *flags, seeds=4):
    """cmd: compile (k01..k11) | extra | extra-cf | s4 | fuzz is separate. -> (listing text or None, json or None, CompletedProcess)"""
    key = (str(binary), cmd, name, flags, seeds)
    if key not in _cache:
        d = SCRATCH / cmd / tag_of(flags)
        d.mkdir(parents=True, exist_ok=True)
        args = [cmd, name, "--out", d] + (["--seeds", seeds] if cmd in ("compile", "s4") else []) + list(flags)
        r = run_bin(binary, *args)
        if r.returncode != 0:
            _cache[key] = (None, None, r)
        else:
            jp = d / (name + ".json")
            _cache[key] = ((d / (name + ".agx3s")).read_text(), json.loads(jp.read_text()) if jp.exists() else None, r)
    return _cache[key]


def stats(binary, cmd, name, *flags):
    """(instructions, registers) from the driver's summary line"""
    _t, _d, r = compile_any(binary, cmd, name, *flags)
    assert r.returncode == 0, r.stdout + r.stderr
    m = re.search(r"ok, (\d+) instructions, (\d+) registers", r.stdout)
    assert m, r.stdout
    return int(m.group(1)), int(m.group(2))


def listing_path(cmd, name, *flags):
    return SCRATCH / cmd / tag_of(flags) / (name + ".agx3s")


def kernel_of(d, sd):
    """interpreter kernel for one seed of a json written by `agx3c compile` / `s4` / `fuzz` (info.nbuf, cfg)"""
    c, nb = d["cfg"], d["info"]["nbuf"]
    cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), nbuf=nb, nin=c["nin"], nout=c["nout"],
                   slot_off={2: 24576} if nb > 2 else {}, xin={int(a): b for a, b in sd.get("xin", {}).items()})
    return ktab.Kernel(0, d["name"], 0, d["fk"], b"", sd["inp"], sd["expw"], cfg)


def mismatch(prog, d, sd, strict=True):
    """run one seed on the interpreter. None = bit-equal, nothing stray, no violation; else a description"""
    try:
        m, out = runner.run_kernel(kernel_of(d, sd), strict=strict, prog=prog)
    except Exception as e:                     # noqa: BLE001  (a misallocated program may fault or hang the interpreter)
        return "interpreter: %s: %s" % (type(e).__name__, str(e)[:80])
    exp = sd["expw"]
    if out[:len(exp)] != exp:
        return "words differ at %s" % [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]][:3]
    if any(w != ktab.SENTINEL for w in out[len(exp):]):
        return "stray write"
    if m.violations:
        return "violation %s" % (m.violations[:1],)
    return None


def write(name, text):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / name
    p.write_text(text)
    return p


def lines_of(*ls):
    return "\n".join(ls) + "\n"

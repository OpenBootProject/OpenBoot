# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the S5 tests (memory / ABI breadth: buffers, sub-word and vector access, ids, shared memory, atomics, divide, booleans).

Everything here needs the Mesa build (build-mesa.sh); without it the tests skip with the reason. Products go to ./scratch/agx3c-scratch-s5/ (never /tmp), the binaries to
$OUT (./scratch/agx3c-build/agx3c). The kernel list, geometry and references are the C ones of kernels/k13..k22; the interpreter runs the listing with the
buffer layout of the kernel table (interp/ktab.py), with every extra input slot as long as the kernel says (runner.setup loads 64 words per slot only).
"""
import json
import os
import subprocess
from pathlib import Path

import pytest

from test_s1_common import (ENV, MESA_BUILD, NSEEDS, OUT, ROOT, agx3c_bin, need_mesa, run_bin, s0dump)  # noqa: F401
from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.interp.machine import Machine
from tools.agx3c.interp import ops  # noqa: F401

SCRATCH = Path(os.environ.get("AGX3C_S5_SCRATCH", "./scratch/agx3c-scratch-s5")) / "pytest"
S5_KERNELS = ["k13", "k14", "k15", "k16", "k17", "k18", "k19", "k20", "k21", "k22"]
SENT = ktab.SENTINEL
_cache = {}


def compile_k(binary, k, *flags, seeds=4, tag=None):
    """-> (listing text or None, json dict or None, CompletedProcess); files under SCRATCH/<tag>/kNN.*"""
    tag = tag or ("plain" if not flags else "_".join(f.strip("-").replace("=", "-") for f in flags))
    key = (str(binary), k, tag, seeds)
    if key not in _cache:
        d = SCRATCH / tag
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, "compile", k, "--out", d, "--seeds", seeds, *flags)
        if r.returncode != 0:
            _cache[key] = (None, None, r)
        else:
            _cache[key] = ((d / (k + ".agx3s")).read_text(), json.loads((d / (k + ".json")).read_text()), r)
    return _cache[key]


def write(name, text):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / name
    p.write_text(text)
    return p


def cfg_of(d, sd):
    c = d["cfg"]
    init = c.get("init", [])
    return ktab.Cfg(grid=tuple(c["grid"]), local=tuple(c["local"]), tgmem=c["tgmem"], w0bits=0, nbuf=c["nbuf"], nin=c["nin"], nout=c["nout"],
                    ninit=len(init), init=list(init), slot_off={int(a): b for a, b in c["slot_off"].items()},
                    xin={int(a): b for a, b in sd.get("xin", {}).items()})


def setup(prog, d, sd, strict=True, trace=None):
    """the buffer layout of runner.setup with extra input slots of any length"""
    c = cfg_of(d, sd)
    k = ktab.Kernel(0, d["name"], 0, d["fk"], b"", sd["inp"], sd["expw"], c)
    m = Machine(prog, c.grid, c.local, tgmem=c.tgmem, strict=strict, trace=trace)
    area = m.mem.map(runner.BASE, runner.AREA)
    for i in range(ktab.X_WORDS):
        w = c.init[i] if i < c.ninit and c.init else ktab.SENTINEL
        area[4 * i:4 * i + 4] = w.to_bytes(4, "little")
    for i in range(c.nin):
        area[ktab.X_IN + 4 * i:ktab.X_IN + 4 * i + 4] = k.inp[i].to_bytes(4, "little")
    for s in range(2, c.nbuf):
        for i, w in enumerate(c.xin.get(s, [])):
            o = c.slot_off[s] + 4 * i
            area[o:o + 4] = w.to_bytes(4, "little")
    ptr = {0: runner.BASE + ktab.X_IN, 1: runner.BASE}
    for s in range(2, c.nbuf):
        ptr[s] = runner.BASE + c.slot_off[s]
    for s, v in ptr.items():
        m.U[2 * s] = v & 0xffffffff
        m.U[2 * s + 1] = v >> 32
    m.out_words = ktab.X_WORDS
    m.area = area
    return m, k


def run_seed(prog, d, sd, strict=True, trace=None):
    """-> (machine, the first nout output words, the whole out region)"""
    m, k = setup(prog, d, sd, strict, trace)
    m.run()
    allw = runner.out_words(m, m.out_words)
    return m, allw[:d["cfg"]["nout"]], allw


def check_kernel(text, d, nseeds=None, strict=True):
    """interpreter == C reference on every seed of the json, strict last use, no stray write beyond nout; -> number of (seed, word) pairs compared"""
    prog = textasm.load(text)
    seeds = d["seeds"][:nseeds] if nseeds else d["seeds"]
    n = 0
    for sd in seeds:
        m, got, allw = run_seed(prog, d, sd, strict=strict)
        assert not m.violations, "seed %d: read after a last-use read: %s" % (sd["seed"], m.violations[:2])
        bad = [(i, got[i], sd["expw"][i]) for i in range(len(got)) if got[i] != sd["expw"][i]]
        assert not bad, "%s seed %d: %d words differ, first (word, got, expected) %s" % (d["name"], sd["seed"], len(bad), [(i, "%08x" % g, "%08x" % e) for i, g, e in bad[:4]])
        stray = [i for i in range(len(got), len(allw)) if allw[i] != SENT]
        assert not stray, "%s seed %d: stray writes at words %s" % (d["name"], sd["seed"], stray[:4])
        n += len(got)
    return n

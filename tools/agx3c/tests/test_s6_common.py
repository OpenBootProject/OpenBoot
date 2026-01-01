# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the S6 tests (spilling to the per-thread stack and kernel arguments by raw pointer-table slot).

Everything needs the Mesa build (build-mesa.sh); without it the tests skip with the reason. Products go to ./scratch/agx3c-scratch-s6/ (never /tmp), the binaries to $OUT.
The interpreter runs a listing with the buffer layout of the kernel table PLUS the S6 fields of the ktabx branch: the declared stack frame (json cfg.frame, specTPR A = B) and the raw
pointer-table slots (cfg.rawmask, per-seed `raw`), exactly as interp/runner.py does for a kernel-table entry.
"""
import json
import os
import re
import subprocess
from pathlib import Path

import pytest

from test_s1_common import (ENV, MESA_BUILD, NSEEDS, OUT, ROOT, agx3c_bin, need_mesa, run_bin, s0dump)  # noqa: F401
from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.interp.machine import Machine
from tools.agx3c.interp import ops  # noqa: F401

SCRATCH = Path(os.environ.get("AGX3C_S6_SCRATCH", "./scratch/agx3c-scratch-s6")) / "pytest"
SENT = ktab.SENTINEL
_cache = {}


def tag_of(flags):
    return "plain" if not flags else re.sub(r"[^A-Za-z0-9_.-]", "_", "_".join(flags))


def compile_k(binary, k, *flags, seeds=4, cmd="compile"):
    """-> (listing text or None, json dict or None, CompletedProcess); files under SCRATCH/<cmd>/<flags>/<k>.*"""
    key = (str(binary), cmd, k, flags, seeds)
    if key not in _cache:
        d = SCRATCH / cmd / tag_of(flags)
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, cmd, k, "--out", d, "--seeds", seeds, *flags)
        jp = d / (k + ".json")
        if r.returncode != 0 or not jp.exists():
            _cache[key] = (None, None, r)
        else:
            _cache[key] = ((d / (k + ".agx3s")).read_text(), json.loads(jp.read_text()), r)
    return _cache[key]


def write(name, text):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / name
    p.write_text(text)
    return p


def cfg_of(d, sd):
    c = d["cfg"]
    init = c.get("init", [])
    raw = {int(a): b for a, b in sd.get("raw", {}).items()}
    return ktab.Cfg(grid=tuple(c["grid"]), local=tuple(c["local"]), tgmem=c["tgmem"], w0bits=0, nbuf=c["nbuf"], nin=c["nin"], nout=c["nout"],
                    ninit=len(init), init=list(init), slot_off={int(a): b for a, b in c["slot_off"].items()},
                    xin={int(a): b for a, b in sd.get("xin", {}).items()}, frame=c.get("frame", 0), rawmask=c.get("rawmask", 0), raw=raw)


def setup(prog, d, sd, strict=True, trace=None, frame=None):
    """runner.setup with the S6 fields (frame / raw slots); `frame` overrides the json's declared frame (the negative tests)"""
    c = cfg_of(d, sd)
    if frame is not None:
        c.frame = frame
    k = ktab.Kernel(0, d["name"], 0, d["fk"], b"", sd["inp"], sd["expw"], c)
    m = runner.setup(k, strict=strict, trace=trace, prog=prog)
    return m, k


def run_seed(prog, d, sd, strict=True, trace=None, frame=None):
    """-> (machine, the first nout output words, the whole out region)"""
    m, k = setup(prog, d, sd, strict, trace, frame)
    m.run()
    allw = runner.out_words(m, m.out_words)
    return m, allw[:d["cfg"]["nout"]], allw


def check_kernel(text, d, nseeds=None, strict=True, frame=None):
    """interpreter == C reference on every seed of the json, strict (last use, stack), no stray write beyond nout; -> number of (seed, word) pairs compared"""
    prog = textasm.load(text)
    seeds = d["seeds"][:nseeds] if nseeds else d["seeds"]
    n = 0
    for sd in seeds:
        m, got, allw = run_seed(prog, d, sd, strict=strict, frame=frame)
        assert not m.violations, "%s seed %d: strict violation: %s" % (d["name"], sd["seed"], m.violations[:2])
        bad = [(i, got[i], sd["expw"][i]) for i in range(len(got)) if got[i] != sd["expw"][i]]
        assert not bad, "%s seed %d: %d words differ, first (word, got, expected) %s" % (d["name"], sd["seed"], len(bad), [(i, "%08x" % g, "%08x" % e) for i, g, e in bad[:4]])
        stray = [i for i in range(len(got), len(allw)) if allw[i] != SENT]
        assert not stray, "%s seed %d: stray writes at words %s" % (d["name"], sd["seed"], stray[:4])
        n += len(got)
    return n


def mismatch(prog, d, sd, strict=True):
    """None = bit-equal, nothing stray, no violation; else a description (an interpreter error counts as a mismatch with its text)"""
    try:
        m, got, allw = run_seed(prog, d, sd, strict=strict)
    except Exception as e:                      # noqa: BLE001
        return "interpreter: %s: %s" % (type(e).__name__, str(e)[:80])
    exp = sd["expw"]
    if got != exp:
        return "words differ at %s" % [(i, hex(got[i]), hex(exp[i])) for i in range(len(exp)) if got[i] != exp[i]][:3]
    if any(w != SENT for w in allw[len(exp):]):
        return "stray write"
    if m.violations:
        return "violation %s" % (m.violations[:1],)
    return None


def stack_ops(text):
    """-> (stores, reloads) of op615 / op14982 lines of a listing"""
    st = len(re.findall(r"^op615 ", text, re.M))
    ld = len(re.findall(r"^op14982 ", text, re.M))
    return st, ld


def stack_words(text):
    ws = set()
    for m in re.finditer(r"^op615 #(0x[0-9a-f]+)", text, re.M):
        ws.add(int(m.group(1), 16) // 2)
    for m in re.finditer(r"^op14982 R\d+, #0x[0-9a-f]+, #(0x[0-9a-f]+)", text, re.M):
        ws.add(int(m.group(1), 16) // 2)
    return ws


def lines_of(*ls):
    return "\n".join(ls) + "\n"

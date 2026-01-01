# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers of the S2 tests (control flow in the back end; design D3 / D5 / D7 stage S2).

Products go to ./scratch/agx3c-scratch-s2/ (never /tmp), the binaries to $OUT (./scratch/agx3c-build/agx3c).
Everything here needs the Mesa build (build-mesa.sh); without it the tests skip with the reason.
"""
import json
import os
import subprocess
from collections import defaultdict
from pathlib import Path

import pytest

from test_s1_common import (ENV, MESA_BUILD, NSEEDS, OUT, ROOT, agx3c_bin, need_mesa, run_bin, run_seed, s0dump)  # noqa: F401
from tools.agx3c.interp import ktab, runner, textasm

SCRATCH = Path(os.environ.get("AGX3C_S2_SCRATCH", "./scratch/agx3c-scratch-s2")) / "pytest"
PROVEN_CF = ["k08", "k09", "k10", "k11"]      # compile on the hardware-precedent shapes
REFUSED_CF = ["k12"]                           # a loop inside a loop: refused (E6)
SENT = ktab.SENTINEL
M = 0xffffffff

_cache = {}


def write(name, text):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / name
    p.write_text(text)
    return p


def compile_k(binary, k, *flags, seeds=4):
    """-> (listing text or None, json dict or None, CompletedProcess). Files under SCRATCH/<tag>/kNN.*"""
    tag = "plain" if not flags else "_".join(f.strip("-") for f in flags)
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


def compile_extra(binary, name, *flags):
    """extra control-flow kernels (be/agx3c_extra_cf.c) -> (listing text, CompletedProcess)"""
    key = (str(binary), "extra", name, flags)
    if key not in _cache:
        d = SCRATCH / "extra"
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, "extra-cf", name, "--out", d, *flags)
        _cache[key] = ((d / (name + ".agx3s")).read_text() if r.returncode == 0 else None, r)
    return _cache[key]


def passes(binary, lines, *flags, name="unit.s"):
    p = write(name, "\n".join(lines) + "\n")
    r = run_bin(binary, "passes", p, *flags)
    return r, [ln for ln in r.stdout.splitlines() if ln.strip()]


def validate(binary, lines, *flags, name="unit.s"):
    p = write(name, "\n".join(lines) + "\n")
    return run_bin(binary, "validate", p, *flags)


def run_words(prog, inp, in2=None, nout=64, nbuf=2, strict=True, trace=None):
    """run a program on the interpreter with explicit buffers (slot 0 = 72 words, slot 2 = 64 words)"""
    inp = list(inp) + [0] * (72 - len(inp))
    cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), nbuf=nbuf, nin=72, nout=nout,
                   slot_off={2: 24576} if nbuf > 2 else {}, xin={2: list(in2)} if nbuf > 2 else {})
    k = ktab.Kernel(0, "t", 0, 0, b"", inp, [0] * nout, cfg)
    return runner.run_kernel(k, strict=strict, prog=prog, trace=trace)


# ---------------------------------------------------------------- lane divergence, measured on the interpreter
class Div:
    """collects from the interpreter trace what the lane masks did at the control-flow instructions of a run"""
    def __init__(self):
        self.partial = defaultdict(int)     # op -> number of executions with 0 < active-after < active-before
        self.full = defaultdict(int)        # all lanes stayed
        self.empty = defaultdict(int)       # no lane stayed
        self.trips = set()                  # (simd, number of executions of op478 with a non-empty mask) per loop run

    def __call__(self, d):
        op = d["insn"].split()[0]
        if op not in ("op602", "op603", "op598", "op599"):
            return
        if op in ("op602", "op603") and "FLAGTRUE" in d["insn"]:
            return                          # a loop push keeps every active lane by definition
        before, after = d["mask_before"], d["mask"]
        if before == 0:
            return
        if after == before:
            self.full[op] += 1
        elif after == 0:
            self.empty[op] += 1
        else:
            self.partial[op] += 1


# ---------------------------------------------------------------- hardware precedents (independent of the C table)
CF_IDS = (602, 603, 597, 598, 599, 478, 482, 595)


def kind(o):
    return "SR" if o[0].startswith("SR_") else o[0]


def ksig(ins):
    return (ins.op, tuple(kind(o) for o in ins.ops))


def constructs(ins):
    """instruction list -> list of construct dicts in textual order (an if scope, or a loop scope with its breaks):
    {kind, n, push: ksig of the push, cmp: ksig of the instruction before the push (the flag writer) or None,
     pop: ksig, breaks: [(ksig of break, ksig of its flag writer)], back: ksig of op478 or None, parent: index or None}"""
    out, stack = [], []
    for i, x in enumerate(ins):
        if x.op in (602, 603):
            loop = x.ops[1][0] == "FLAGTRUE"
            c = {"kind": "loop" if loop else "if", "n": x.ops[2][1], "push": ksig(x),
                 "cmp": None if loop else ksig(ins[i - 1]), "pop": None, "breaks": [], "back": None,
                 "parent": stack[-1] if stack else None, "idx": len(out), "at": i}
            out.append(c)
            stack.append(len(out) - 1)
        elif x.op == 597 and stack:
            j = stack.pop()
            out[j]["pop"] = ksig(x)
            out[j]["pop_at"] = i
        elif x.op in (598, 599) and stack:
            out[stack[-1]]["breaks"].append((ksig(x), ksig(ins[i - 1])))
        elif x.op == 478 and stack:
            out[stack[-1]]["back"] = ksig(x)
    return out


def own_sig(c):
    return (c["kind"], c["n"], c["push"], c["cmp"], c["pop"], tuple(sorted(set(c["breaks"]))), c["back"])


def hw_kernels():
    """[(name, [Insn])] of the hardware-passed kernels: the kernel table (verdict PASS / RETRY_PASS) and the passed replays"""
    from tools.agx3c import census
    from tools.agx3c.interp import decoder
    v = json.load(open(ROOT / "tests" / "data" / "hw_verdicts.json"))
    out = []
    for k in ktab.load():
        if census.passed(k.name, v):
            out.append((k.name, decoder.decode(k.code)))
    for n, code in census.replay_kernels().items():
        if census.passed(n, v):
            out.append((n, decoder.decode(code)))
    return out


class HwTable:
    def __init__(self):
        self.own = defaultdict(set)       # (kind, n, push ksig, cmp ksig, pop ksig) -> kernels
        self.brk = defaultdict(set)       # (n, break ksig, flag writer ksig) -> kernels
        self.loop_back = defaultdict(set)  # (n, back ksig) -> kernels
        self.edge = defaultdict(set)      # ((pkind, pn), (ckind, cn)) -> kernels
        self.sib = defaultdict(set)       # ((kind, n), (kind, n)) adjacent siblings -> kernels
        for name, ins in hw_kernels():
            cs = constructs(ins)
            for c in cs:
                self.own[(c["kind"], c["n"], c["push"], c["cmp"], c["pop"])].add(name)
                for b in c["breaks"]:
                    self.brk[(c["n"], b[0], b[1])].add(name)
                if c["back"]:
                    self.loop_back[(c["n"], c["back"])].add(name)
                if c["parent"] is not None:
                    p = cs[c["parent"]]
                    self.edge[((p["kind"], p["n"]), (c["kind"], c["n"]))].add(name)
            for a in cs:
                for b in cs:
                    # adjacent siblings: the second push (with or without its own flag compare) follows the first one's pop
                    if a is not b and a["parent"] == b["parent"] and a.get("pop_at") is not None and b["at"] - a["pop_at"] in (1, 2):
                        self.sib[((a["kind"], a["n"]), (b["kind"], b["n"]))].add(name)


def precedent_of(hw, cs):
    """-> list of (our construct description, hw kernels showing it or None) for every construct (own shape, breaks, back edge,
    parent edge, sibling pair) of the constructs list cs"""
    rows = []
    for c in cs:
        for o in cs:
            if o is not c and o["parent"] == c["parent"] and o.get("pop_at") is not None and c["at"] - o["pop_at"] in (1, 2):
                rows.append(("  sibling %s%d after %s%d" % (c["kind"], c["n"], o["kind"], o["n"]),
                             hw.sib.get(((o["kind"], o["n"]), (c["kind"], c["n"])))))
        d = "%s n=%d push=op%d cmp=%s pop=op%d" % (c["kind"], c["n"], c["push"][0], "op%d" % c["cmp"][0] if c["cmp"] else "-", c["pop"][0] if c["pop"] else -1)
        rows.append((d, hw.own.get((c["kind"], c["n"], c["push"], c["cmp"], c["pop"]))))
        for b in sorted(set(c["breaks"])):
            rows.append(("  break op%d n=%d after op%d" % (b[0][0], c["n"], b[1][0]), hw.brk.get((c["n"], b[0], b[1]))))
        if c["back"]:
            rows.append(("  back edge op%d n=%d" % (c["back"][0], c["n"]), hw.loop_back.get((c["n"], c["back"]))))
        if c["parent"] is not None:
            p = cs[c["parent"]]
            rows.append(("  nesting %s%d inside %s%d" % (c["kind"], c["n"], p["kind"], p["n"]),
                         hw.edge.get(((p["kind"], p["n"]), (c["kind"], c["n"])))))
    return rows

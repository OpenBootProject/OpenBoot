# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Shared helpers and fixtures of the S1 tests (the back end, design D5/D6/D7 stage S1).

Everything here needs the Mesa build (build-mesa.sh); without it the S1 tests skip with the reason.
Products go to ./scratch/agx3c-scratch-s1/ (never /tmp); the binaries to $OUT (./scratch/agx3c-build/agx3c).
"""
import json
import os
import subprocess
from pathlib import Path

import pytest

from tools.agx3c.interp import ktab, runner, textasm

ROOT = Path(__file__).resolve().parent.parent
MESA_BUILD = Path(os.environ.get("MESA_BUILD", "./scratch/agx3c-build/mesa"))
OUT = Path(os.environ.get("OUT", "./scratch/agx3c-build/agx3c"))
SCRATCH = Path(os.environ.get("AGX3C_S1_SCRATCH", "./scratch/agx3c-scratch-s1")) / "pytest"
S1_KERNELS = ["k%02d" % i for i in range(1, 8)]
CF_KERNELS = ["k%02d" % i for i in range(8, 13)]
NSEEDS = 200
ENV = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")


def need_mesa():
    if not (MESA_BUILD / "agx3c_flags.mk").is_file():
        pytest.skip("Mesa build %s absent: run tools/agx3c/build-mesa.sh" % MESA_BUILD)


def _make(*targets):
    env = dict(ENV, MESA_BUILD=str(MESA_BUILD), OUT=str(OUT))
    r = subprocess.run(["make", "-C", str(ROOT), *targets], env=env, capture_output=True, text=True)
    assert r.returncode == 0, "make %s failed:\n%s%s" % (targets, r.stdout, r.stderr)


@pytest.fixture(scope="session")
def agx3c_bin():
    need_mesa()
    _make("be")
    return OUT / "agx3c"


@pytest.fixture(scope="session")
def s0dump():
    """directory with the S0 per-kernel JSON (200 seeds: inputs and C-reference output words)"""
    need_mesa()
    _make("dump")
    return OUT / "dump"


def run_bin(binary, *args, input_text=None):
    return subprocess.run([str(binary), *map(str, args)], capture_output=True, text=True, env=ENV)


_compiled = {}


def compile_kernel(binary, k, seeds=4):
    """-> (listing text, json dict, CompletedProcess); files under SCRATCH/kNN.*"""
    key = (str(binary), k, seeds)
    if key not in _compiled:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, "compile", k, "--out", SCRATCH, "--seeds", seeds)
        if r.returncode != 0:
            _compiled[key] = (None, None, r)
        else:
            _compiled[key] = ((SCRATCH / (k + ".agx3s")).read_text(), json.loads((SCRATCH / (k + ".json")).read_text()), r)
    return _compiled[key]


def write_listing(name, text):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / name
    p.write_text(text)
    return p


def passes(binary, lines, *flags, name="unit.s"):
    """run `agx3c passes` on listing lines -> (CompletedProcess, [output lines])"""
    p = write_listing(name, "\n".join(lines) + "\n")
    r = run_bin(binary, "passes", p, *flags)
    return r, [l for l in r.stdout.splitlines() if l.strip()]


def insns(lines):
    """listing lines -> [Insn] (interpreter text front end)"""
    return textasm.load(list(lines))


def kernel_of(d, sd):
    """interpreter kernel object for one S0 seed of kernel JSON d"""
    nb = d["nbuf"]
    cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), nbuf=nb, nin=d["nin"], nout=d["nout"],
                   slot_off={2: 24576} if nb > 2 else {},
                   xin={int(a): b for a, b in sd.get("xin", {}).items()})
    return ktab.Kernel(0, d["name"], 0, d["fk"], b"", sd["inp"], sd["expw"], cfg)


def run_seed(prog, d, sd, strict=True):
    """-> (machine, output words over the whole out region)"""
    return runner.run_kernel(kernel_of(d, sd), strict=strict, prog=prog)

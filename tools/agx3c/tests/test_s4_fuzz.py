# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S4: differential fuzz of the register allocator (the main proof).

`agx3c fuzz` (be/agx3c_s4.c) builds seeded random programs with nir_builder: straight-line integer code over the supported ops (add sub mul and or xor shifts
neg not, immediates small and large, compares + bcsel, imad shapes), loads at gid + 0..7, variables merged into phis (if / else with stores in the arms at nest 1,
pure nested ifs, one loop with 1..6 carried variables, a swap, divergent trip counts 0..7, if-converted ifs inside the loop), live-across values, 1..6 stores.
The reference is the S0 NIR evaluator run on the LOWERED NIR of the same program (nir/agx3c_eval.c; the allocator is not involved), 8 input sets x 64 lanes
each. The listing runs on the strict interpreter: words equal, no stray write, no read after a last-use read, lint clean.

Corpus: programs 0..299 (generator + evaluator are deterministic; the digest of their expected words is pinned in tests/data/s4_fuzz_corpus.sha256, so a
change of the generator is a visible decision). Variants: compact, corpus policy, compact without coalescing. Teeth: with the deliberate misallocation hook the
validator refuses at compile time, and with the validator off the interpreter finds the miscompilation in most programs."""
import hashlib
import json
import re
import subprocess
from pathlib import Path

import pytest

from test_s4_common import ENV, SCRATCH, agx3c_bin, mismatch, run_bin  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

N = 300
SEEDS = 8
DIGEST = Path(__file__).resolve().parent / "data" / "s4_fuzz_corpus.sha256"
VARIANTS = {"compact": [], "corpus": ["--ra-policy=corpus"], "nocoalesce": ["--ra-no-coalesce"]}
_runs = {}


def fuzz(binary, tag, flags, start=0, count=N, seeds=SEEDS):
    key = (tag, start, count, seeds)
    if key not in _runs:
        d = SCRATCH / "fuzz" / ("%s_%d_%d" % (tag, start, count))
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, "fuzz", "--from", start, "--count", count, "--out", d, "--seeds", seeds, *flags)
        _runs[key] = (d, r)
    return _runs[key]


def check_dir(d, start, count, lint=True, skip=()):
    bad, regs, copies = [], 0, 0
    for n in range(start, start + count):
        if n in skip:
            continue
        name = "fz%d" % n
        text = (d / (name + ".agx3s")).read_text()
        dd = json.loads((d / (name + ".json")).read_text())
        prog = textasm.load(text)
        if lint and lastuse.lint(prog) != []:
            bad.append((name, "lint"))
            continue
        for sd in dd["seeds"]:
            m = mismatch(prog, dd, sd)
            if m:
                bad.append((name, sd["seed"], m))
                break
        regs = max(regs, dd["info"]["num_gprs"])
    return bad, regs


@pytest.mark.parametrize("variant", sorted(VARIANTS))
def test_differential_fuzz_300_programs(agx3c_bin, variant):
    d, r = fuzz(agx3c_bin, variant, VARIANTS[variant])
    lines = r.stdout.splitlines()
    assert r.returncode == 0, "\n".join(ln for ln in lines if ": ok" not in ln)[:2000]
    assert len(lines) == N and all(": ok," in ln for ln in lines)
    bad, regs = check_dir(d, 0, N)
    assert bad == [], "mismatches (program, input seed, what): %s" % bad[:5]
    copies = sum(int(re.search(r"(\d+) phi copies", ln).group(1)) for ln in lines)
    live = max(int(re.search(r"(\d+) live at most", ln).group(1)) for ln in lines)
    texts = [(d / ("fz%d.agx3s" % n)).read_text() for n in range(N)]
    loops = sum("op478" in t for t in texts)
    ifs = sum(bool(re.search(r"op602 #0x\w+, FLAG0", t)) for t in texts)
    print("\nfuzz[%s]: %d programs x %d input sets x 64 lanes: 0 mismatches; %d with a loop, %d with a flagged if; %d phi copies coalesced; "
          "max registers %d, max live %d" % (variant, N, SEEDS, loops, ifs, copies, regs, live))
    assert loops >= 120 and ifs >= 150                          # the corpus really exercises control flow
    if variant != "nocoalesce":
        assert copies >= 500


def test_corpus_is_pinned(agx3c_bin):
    """the expected words of input set 0 of programs 0..299 (a function of the generator and the evaluator only) have a pinned digest"""
    d, _r = fuzz(agx3c_bin, "compact", VARIANTS["compact"])
    h = hashlib.sha256()
    for n in range(N):
        dd = json.loads((d / ("fz%d.json" % n)).read_text())
        h.update(("fz%d:%d:" % (n, dd["cfg"]["nout"])).encode() + json.dumps(dd["seeds"][0]["expw"]).encode())
    assert DIGEST.exists(), "the pinned digest %s is missing: a test never pins itself (review F6); compute it deliberately and commit it" % DIGEST
    assert h.hexdigest() == DIGEST.read_text().split()[0], "the fuzz corpus changed: update tests/data/s4_fuzz_corpus.sha256 deliberately"


def test_generation_is_deterministic(agx3c_bin, tmp_path):
    d, _r = fuzz(agx3c_bin, "compact", VARIANTS["compact"])
    r = run_bin(agx3c_bin, "fuzz", "--from", 100, "--count", 25, "--out", tmp_path, "--seeds", SEEDS)
    assert r.returncode == 0
    for n in range(100, 125):
        assert (tmp_path / ("fz%d.agx3s" % n)).read_text() == (d / ("fz%d.agx3s" % n)).read_text()
        assert (tmp_path / ("fz%d.json" % n)).read_text() == (d / ("fz%d.json" % n)).read_text()


def test_a_seed_range_far_away_also_passes(agx3c_bin):
    """another range of the seed space (not part of the pinned corpus). A few programs trip an assertion inside Mesa's NIR passes of the S0 pipeline
    (the fuzz driver reports them as "S0 pipeline abort"; they never reach the back end): at most 3 per cent are tolerated, every other program must compile and match"""
    d, r = fuzz(agx3c_bin, "compact", [], start=10000, count=120)
    lines = r.stdout.splitlines()
    aborts = [ln for ln in lines if "S0 pipeline abort" in ln]
    assert all(": ok," in ln for ln in lines if ln not in aborts), [ln for ln in lines if ": ok," not in ln and ln not in aborts]
    assert len(aborts) <= 4
    skip = {int(ln.split(":")[0][2:]) for ln in aborts}
    bad, _regs = check_dir(d, 10000, 120, skip=skip)
    assert bad == []


def test_the_fuzz_has_teeth_validator(agx3c_bin):
    """the deliberately misallocated compile is refused by the allocation validator"""
    r = run_bin(agx3c_bin, "fuzz", "--from", 0, "--count", 40, "--test-bad-ra")
    errs = [ln for ln in r.stdout.splitlines() if "two live values in one register" in ln]
    assert r.returncode == 1 and len(errs) >= 30, r.stdout[:400]


def test_the_fuzz_has_teeth_interpreter(agx3c_bin):
    """with the validator off, the misallocated programs are miscompiled and the differential check finds it"""
    d = SCRATCH / "fuzz" / "bad"
    d.mkdir(parents=True, exist_ok=True)
    r = run_bin(agx3c_bin, "fuzz", "--from", 0, "--count", 100, "--out", d, "--seeds", 4, "--test-bad-ra", "--test-skip-validate")
    assert r.returncode == 0, r.stdout[-300:]
    found = 0
    for n in range(100):
        text = (d / ("fz%d.agx3s" % n)).read_text()
        dd = json.loads((d / ("fz%d.json" % n)).read_text())
        prog = textasm.load(text)
        if lastuse.lint(prog) != [] or any(mismatch(prog, dd, sd) for sd in dd["seeds"]):
            found += 1
    assert found >= 70, found

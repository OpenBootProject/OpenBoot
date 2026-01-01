# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, finding D: the broader fuzz corpus `fuzz8` (floats built from small integers, pair / quad loads and stores, per-lane atomics, memory in an if at nest 2, register limits that spill)
and the second reference: every program is also evaluated on the NIR BEFORE our own lowering passes (agx3c_lower_continue, agx3c_lower_idiv, agx3c_fix_bool_consts, nir_lower_bool_to_int32 ...),
so that a bug in those passes shows (the expected words of the json are then the unlowered result and the interpreter run of the listing fails).

Not covered by the fuzz (stated, not hidden): threadgroup memory and barriers (the lane-by-lane NIR evaluator cannot run a barrier: tests/test_s5_kernels.py k15 has its own whole-dispatch C reference),
loops nested in loops (refused by the back end), floats from arbitrary bit patterns (inf / NaN / denormals: the interpreter's float model is for finite normal values)."""
import hashlib
import json
import re
from pathlib import Path

import pytest

from test_s4_common import SCRATCH, agx3c_bin, run_bin  # noqa: F401
from tools.agx3c import fuzz7

N = 300
DIGEST = Path(__file__).resolve().parent / "data" / "s8_fuzz_corpus.sha256"
_cache = {}


def fuzz8(agx3c_bin, cmd="fuzz8", start=0, count=N, env=None, tag=""):
    key = (cmd, start, count, tag)
    if key not in _cache:
        d = SCRATCH / "fix1" / ("%s_%d_%d%s" % (cmd, start, count, tag))
        d.mkdir(parents=True, exist_ok=True)
        import os
        import subprocess
        r = subprocess.run([str(agx3c_bin), cmd, "--from", str(start), "--count", str(count), "--seeds", "2", "--out", str(d)], capture_output=True, text=True,
                           env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1", **(env or {})))
        _cache[key] = (d, r)
    return _cache[key]


def test_fuzz8_300_programs_match_the_interpreter(agx3c_bin):
    d, r = fuzz8(agx3c_bin)
    lines = [ln for ln in r.stdout.splitlines() if ln.startswith("fz8_")]
    ok = [ln for ln in lines if ": ok," in ln]
    refused = [ln for ln in lines if ": ok," not in ln]
    assert len(lines) == N
    # refusals are the back end's own (register limit with tuples, else arm with side effects at nest 2): clean messages only, no crash / abort
    assert all("error:" in ln and "S0 pipeline abort" not in ln for ln in refused), refused[:3]
    assert len(ok) >= 230, len(ok)
    bad = []
    feat = {"float": 0, "pair": 0, "quad": 0, "atomic": 0, "nest2": 0, "spill": 0, "loop": 0}
    for ln in ok:
        name = ln.split(":")[0]
        why = fuzz7.check_one(str(d / (name + ".json")), 2)
        if why:
            bad.append((name, why))
        t = (d / (name + ".agx3s")).read_text()
        feat["float"] += bool(re.search(r"^op(1020|3312|2212|12104|10225) ", t, re.M))
        feat["pair"] += bool(re.search(r"^op(13564|17342) ", t, re.M))
        feat["quad"] += bool(re.search(r"^op(13582|17360) ", t, re.M))
        feat["atomic"] += "op10914 " in t
        feat["nest2"] += bool(re.search(r"^op602 #0x0, FLAG0, #0x2", t, re.M))
        feat["spill"] += "op615 " in t
        feat["loop"] += "op478" in t
    print("fuzz8: %d compiled, %d refused, 0 mismatches expected; features %s" % (len(ok), len(refused), feat))
    assert bad == [], bad[:3]
    assert feat["float"] >= 80 and feat["pair"] >= 80 and feat["quad"] >= 80 and feat["atomic"] >= 20 and feat["nest2"] >= 20 and feat["spill"] >= 50 and feat["loop"] >= 50, feat


def test_raw_evaluation_agrees_on_every_program_of_every_corpus(agx3c_bin):
    """the unlowered NIR and the lowered NIR give the same words (idiv, continue, bool lowering are right on these programs); programs the evaluator cannot run raw are counted"""
    tot = unavailable = 0
    for cmd in ("fuzz", "fuzz5", "fuzz7", "fuzz8"):
        d, r = fuzz8(agx3c_bin, cmd, 0, 150)
        for ln in r.stdout.splitlines():
            m = re.search(r"raw-eval (\w+) checked (\d+) mismatch (\d+)", ln)
            if m:
                tot += 1
                unavailable += m.group(1) != "on"
                assert m.group(3) == "0", ln
    print("raw evaluation: %d programs, %d where the evaluator cannot run the unlowered NIR" % (tot, unavailable))
    assert tot >= 500 and unavailable <= tot * 0.25


def test_raw_evaluation_has_teeth(agx3c_bin):
    """a deliberately wrong lowered NIR (the first ixor becomes an ior) is found by the raw evaluation AND by the interpreter run (the json expects the unlowered result)"""
    d, r = fuzz8(agx3c_bin, "fuzz", 0, 6, env={"AGX3C_TEST_CORRUPT_LOWERED": "1"}, tag="_corrupt")
    ms = [int(m.group(1)) for m in re.finditer(r"raw-eval on checked \d+ mismatch (\d+)", r.stdout)]
    assert len(ms) == 6 and all(x > 0 for x in ms), r.stdout[-400:]
    assert sum(fuzz7.check_one(str(d / ("fz%d.json" % n)), 2) is not None for n in range(6)) >= 5


def test_fuzz8_corpus_is_pinned(agx3c_bin):
    d, r = fuzz8(agx3c_bin)
    h = hashlib.sha256()
    for n in range(N):
        p = d / ("fz8_%d.json" % n)
        if p.exists():
            dd = json.loads(p.read_text())
            h.update(("fz8_%d:%d:" % (n, dd["cfg"]["nout"])).encode() + json.dumps(dd["seeds"][0]["expw"]).encode())
    assert DIGEST.exists(), "pinned digest missing: a test never pins itself"
    assert h.hexdigest() == DIGEST.read_text().split()[0], "the fuzz8 corpus changed: recompute tests/data/s8_fuzz_corpus.sha256 deliberately"


def test_the_pinned_digests_exist():
    for n in ("s4", "s5", "s8"):
        assert (Path(__file__).resolve().parent / "data" / ("%s_fuzz_corpus.sha256" % n)).exists()


def test_older_corpus_digests_are_unchanged_by_the_new_generator(agx3c_bin):
    """the S4 corpus digest still holds (the old generators' random streams are untouched): the pinned test of test_s4_fuzz.py / test_s5_fuzz.py runs on the same binary"""
    assert (Path(__file__).resolve().parent / "data" / "s4_fuzz_corpus.sha256").read_text().split()[0] == "56ff68c6e98b7c61593caf0a9e027b03bb36c11ff2b81b203c26640ae16f9bac"

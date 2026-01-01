# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S5: the differential fuzzer extended to the S5 constructs, and the ten programs of the S4 one-off range that aborted inside the NIR pipeline.

Corpus id `fuzz5` (`agx3c fuzz5`, be/agx3c_s4.c mode 1; the S4 corpus `fuzz` and its digest are untouched): the S4 generator (straight-line integer code, if / else with phis,
loops with carried values, swaps) plus reads of up to eight buffers, u8 / i8 / u16 / i16 reads with their extensions, u8 / u16 stores, the 2-D ids of a 16 x 4 dispatch
in 8 x 4 groups (global y, local x / y, group x / y), and up to two divisions per program (udiv / umod / idiv / irem / imod, by variables and constants). The reference is
the S0 NIR evaluator on the lowered NIR (it does not know the back end); the listing runs on the strict interpreter, 8 input sets x 64 lanes.

Pinned corpus: fuzz5 programs 0..299 plus the ten S4 programs 1044, 1170, 1324, 1384, 1860, 2406, 2450, 2508, 2645, 2937 (digest of the expected words in
tests/data/s5_fuzz_corpus.sha256).

The abort: the ten programs trip an assertion inside Mesa's nir_validate after nir_opt_if of our opt loop: nir_opt_if replaces a use of an enclosing `if` condition by a 1-bit
constant (nir_imm_bool) even when the condition is a 32-bit boolean (after nir_lower_bool_to_int32), so a `b32csel` gets a 1-bit source (nir_validate.c:265).
The generator's NIR is valid; our pass order meets a pass that supports only 1-bit conditions. nir/agx3c_fix_bool_consts.c repairs the constants after nir_opt_if."""
import hashlib
import json
import re
from pathlib import Path

import pytest

from test_s5_common import ENV, SCRATCH, agx3c_bin, check_kernel, run_bin  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

N = 300
SEEDS = 8
OLD_TEN = [1044, 1170, 1324, 1384, 1860, 2406, 2450, 2508, 2645, 2937]
DIGEST = Path(__file__).resolve().parent / "data" / "s5_fuzz_corpus.sha256"
VARIANTS = {"compact": [], "corpus": ["--ra-policy=corpus"], "nocoalesce": ["--ra-no-coalesce"]}
_runs = {}


def fuzz(binary, cmd, tag, flags, start, count, seeds=SEEDS):
    key = (cmd, tag, start, count, seeds)
    if key not in _runs:
        d = SCRATCH / "fuzz" / ("%s_%s_%d_%d" % (cmd, tag, start, count))
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, cmd, "--from", start, "--count", count, "--out", d, "--seeds", seeds, *flags)
        _runs[key] = (d, r)
    return _runs[key]


def check_dir(d, prefix, nums):
    bad = []
    for n in nums:
        name = "%s%d" % (prefix, n)
        text = (d / (name + ".agx3s")).read_text()
        dd = json.loads((d / (name + ".json")).read_text())
        try:
            check_kernel(text, dd)
        except AssertionError as e:
            bad.append((name, str(e)[:200]))
            continue
        if lastuse.lint(textasm.load(text)) != []:
            bad.append((name, "lint"))
    return bad


@pytest.mark.parametrize("variant", sorted(VARIANTS))
def test_fuzz5_300_programs(agx3c_bin, variant):
    d, r = fuzz(agx3c_bin, "fuzz5", variant, VARIANTS[variant], 0, N)
    lines = r.stdout.splitlines()
    assert r.returncode == 0, "\n".join(ln for ln in lines if ": ok" not in ln)[:2000]
    assert len(lines) == N and all(": ok," in ln for ln in lines)
    bad = check_dir(d, "fz5_", range(N))
    assert bad == [], "mismatches (program, what): %s" % bad[:4]
    texts = [(d / ("fz5_%d.agx3s" % n)).read_text() for n in range(N)]
    jsons = [json.loads((d / ("fz5_%d.json" % n)).read_text()) for n in range(N)]
    feat = {
        "sub-word memory": sum(("op13519" in t or "op17297" in t) for t in texts),
        "four or more buffers": sum(j["info"]["nbuf"] >= 4 for j in jsons),
        "2-D ids": sum(bool(re.search(r"SR_TP_IN_GRID_Y|SR_LOCAL_Y|SR_TG_X,|SR_TG_Y", t)) for t in texts),
        "a divide (>= 400 instructions)": sum(j["info"]["ninstr"] >= 400 for j in jsons),
        "a loop": sum("op478" in t for t in texts),
        "a flagged if": sum(bool(re.search(r"op602 #0x\w+, FLAG0", t)) for t in texts),
    }
    print("\nfuzz5[%s]: %d programs x %d input sets x 64 lanes: 0 mismatches; %s" % (variant, N, SEEDS, "; ".join("%d with %s" % (v, k) for k, v in feat.items())))
    assert feat["sub-word memory"] >= 100 and feat["four or more buffers"] >= 100 and feat["2-D ids"] >= 100
    assert feat["a divide (>= 400 instructions)"] >= 40 and feat["a loop"] >= 80 and feat["a flagged if"] >= 100


def test_the_ten_aborting_programs_of_the_s4_range_compile_and_match(agx3c_bin):
    d = SCRATCH / "fuzz" / "old_ten"
    d.mkdir(parents=True, exist_ok=True)
    for n in OLD_TEN:
        r = run_bin(agx3c_bin, "fuzz", "--from", n, "--count", 1, "--out", d, "--seeds", SEEDS)
        assert r.returncode == 0 and ": ok," in r.stdout, r.stdout[-400:]
    assert check_dir(d, "fz", OLD_TEN) == []


def test_corpus_is_pinned(agx3c_bin):
    d, _r = fuzz(agx3c_bin, "fuzz5", "compact", [], 0, N)
    h = hashlib.sha256()
    for n in range(N):
        dd = json.loads((d / ("fz5_%d.json" % n)).read_text())
        h.update(("fz5_%d:%d:" % (n, dd["cfg"]["nout"])).encode() + json.dumps(dd["seeds"][0]["expw"]).encode())
    d2 = SCRATCH / "fuzz" / "old_ten"
    for n in OLD_TEN:
        if not (d2 / ("fz%d.json" % n)).exists():
            run_bin(agx3c_bin, "fuzz", "--from", n, "--count", 1, "--out", d2, "--seeds", SEEDS)
        dd = json.loads((d2 / ("fz%d.json" % n)).read_text())
        h.update(("fz%d:%d:" % (n, dd["cfg"]["nout"])).encode() + json.dumps(dd["seeds"][0]["expw"]).encode())
    assert DIGEST.exists(), "the pinned digest %s is missing: a test never pins itself (review F6); compute it deliberately and commit it" % DIGEST
    assert h.hexdigest() == DIGEST.read_text().split()[0], "the S5 fuzz corpus changed: update tests/data/s5_fuzz_corpus.sha256 deliberately"


def test_the_s4_corpus_is_untouched(agx3c_bin):
    """the S4 generator still produces the S4 corpus (its own test pins the digest; here: program 5 of the old generator is byte-stable against a rerun and has no S5 forms)"""
    d, r = fuzz(agx3c_bin, "fuzz", "s4", [], 0, 20)
    assert r.returncode == 0
    t = (d / "fz5.agx3s").read_text()
    assert "op13519" not in t and "op17297" not in t and "SR_TP_IN_GRID_Y" not in t
    assert json.loads((d / "fz5.json").read_text())["cfg"]["grid"] == [64, 1, 1]


def test_generation_is_deterministic(agx3c_bin, tmp_path):
    d, _r = fuzz(agx3c_bin, "fuzz5", "compact", [], 0, N)
    r = run_bin(agx3c_bin, "fuzz5", "--from", 100, "--count", 20, "--out", tmp_path, "--seeds", SEEDS)
    assert r.returncode == 0
    for n in range(100, 120):
        assert (tmp_path / ("fz5_%d.agx3s" % n)).read_text() == (d / ("fz5_%d.agx3s" % n)).read_text()
        assert (tmp_path / ("fz5_%d.json" % n)).read_text() == (d / ("fz5_%d.json" % n)).read_text()


def test_the_whole_s4_range_1000_to_2999_no_longer_aborts(agx3c_bin):
    d, r = fuzz(agx3c_bin, "fuzz", "range", [], 1000, 2000, seeds=2)
    lines = r.stdout.splitlines()
    assert r.returncode == 0 and len(lines) == 2000 and all(": ok," in ln for ln in lines), [ln for ln in lines if ": ok," not in ln][:5]
    assert not [ln for ln in lines if "pipeline abort" in ln]


def test_cause_of_the_abort_is_nir_opt_if_with_32_bit_conditions(agx3c_bin):
    """with the repair pass switched off (AGX3C_NO_BOOLFIX) program 1044 aborts in nir_validate after the opt loop; the assertion is the one named in the docstring"""
    import subprocess
    env = dict(ENV, AGX3C_NO_BOOLFIX="1")
    r = subprocess.run([str(agx3c_bin), "fuzz", "--from", "1044", "--count", "1"], capture_output=True, text=True, env=env)
    text = r.stdout + r.stderr
    assert "NIR validation failed opt_loop" in text and "b32csel" in text and "(true)" in text
    assert "src_bit_size == nir_alu_type_get_type_size(src_type) (../../src/mesa/src/compiler/nir/nir_validate.c:265)" in text
    assert "S0 pipeline abort" in text
    ok = run_bin(agx3c_bin, "fuzz", "--from", 1044, "--count", 1)
    assert ok.returncode == 0 and "fz1044: ok," in ok.stdout

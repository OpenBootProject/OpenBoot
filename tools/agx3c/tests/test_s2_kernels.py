# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S2 exit criteria (design D7): k08..k11 compile on hardware-precedent control-flow shapes; the interpreter, running the emitted listing
with strict last-use checking, is bit-equal to the C reference on the S0 seed set (200 seeds x 64 lanes), lanes of one simdgroup take
different paths (measured on the interpreter's mask trace, not assumed), the Python lint and the back end's validators accept.
k12 (a loop inside a loop) is refused by default because no hardware-passed kernel nests loop scopes (E6); with --unproven it compiles
and the same differential runs (an interpreter experiment, flagged in the listing header)."""
import json

import pytest

from test_s2_common import (NSEEDS, PROVEN_CF, M, SENT, Div, agx3c_bin, compile_k, run_bin, run_seed, run_words,  # noqa: F401
                            s0dump, write)
from tools.agx3c.interp import lastuse, ktab, textasm


@pytest.mark.parametrize("k", PROVEN_CF)
def test_compiles_with_control_flow(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k)
    assert r.returncode == 0, r.stderr
    assert text.splitlines()[0].startswith("; agx3c S2 " + k)
    assert "UNPROVEN" not in text
    assert text.rstrip().endswith("op706 #0x0")
    assert any(ln.startswith(("op602", "op603")) for ln in text.splitlines())
    assert d["name"] == k and d["layout"] == "ktab" and d["bytes"] is None
    assert d["info"]["frame_words"] == 0 and d["info"]["tgmem_bytes"] == 0
    assert d["info"]["num_gprs"] <= 126
    pushes = sum(1 for ln in text.splitlines() if ln.startswith(("op602", "op603")))
    pops = sum(1 for ln in text.splitlines() if ln.startswith("op597"))
    assert pushes == pops


@pytest.mark.parametrize("k", PROVEN_CF)
def test_interpreter_equals_reference_strict(agx3c_bin, s0dump, k):
    """200 seeds x 64 lanes, bit-exact, nothing stray, no read after a last-use read"""
    text, _d, r = compile_k(agx3c_bin, k)
    assert r.returncode == 0, r.stderr
    prog = textasm.load(text)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    assert len(s0["seeds"]) >= NSEEDS
    for sd in s0["seeds"][:NSEEDS]:
        m, out = run_seed(prog, s0, sd, strict=True)
        exp = sd["expw"]
        assert out[:len(exp)] == exp, "%s seed %d: words differ at %s" % (
            k, sd["seed"], [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]][:4])
        assert all(w == SENT for w in out[len(exp):]), "%s seed %d: stray write" % (k, sd["seed"])
        assert not m.violations, "%s seed %d: %s" % (k, sd["seed"], m.violations[:2])


@pytest.mark.parametrize("k", PROVEN_CF)
def test_lastuse_lint_clean(agx3c_bin, k):
    text, _d, _r = compile_k(agx3c_bin, k)
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    t = lastuse.jump_target_by_offset(prog)
    assert lastuse.renormalise(prog, t) == []
    # the converse (every value's final read carries #0x10) holds outside loops; inside a loop a loop-live value is deliberately never
    # dropped (design 6.2), so only the direction "a drop is a real last use" is asserted here: lint + renormalise above
    succ = lastuse.successors(prog, t)
    rw, lo = lastuse.liveness(prog, succ)
    for i, ins in enumerate(prog):
        for _oi, hs, mi in rw[i][0]:
            if lastuse.mod_of(ins, mi) & 0x10:
                assert lastuse.is_last(rw[i], lo[i], hs), "%s: instruction %d (%s): a drop on a value that is read again" % (k, i, ins.text())


@pytest.mark.parametrize("k", PROVEN_CF)
def test_backend_validators_accept_the_listing(agx3c_bin, k):
    text, _d, _r = compile_k(agx3c_bin, k)
    p = write(k + ".agx3s", text)
    r = run_bin(agx3c_bin, "validate", p, "--waits")
    assert r.returncode == 0 and "valid" in r.stdout, r.stdout + r.stderr


@pytest.mark.parametrize("k", PROVEN_CF)
def test_json_matches_s0_dump(agx3c_bin, s0dump, k):
    _text, d, _r = compile_k(agx3c_bin, k)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    assert d["info"]["nbuf"] == s0["nbuf"] and d["cfg"]["nout"] == s0["nout"] and d["cfg"]["nin"] == s0["nin"]
    assert d["seeds"] == s0["seeds"][:len(d["seeds"])]
    assert d["inp"] == s0["seeds"][0]["inp"] and d["expw"] == s0["seeds"][0]["expw"]


def test_compile_is_deterministic(agx3c_bin, tmp_path):
    for k in ("k09", "k11"):
        a, _, _ = compile_k(agx3c_bin, k)
        r = run_bin(agx3c_bin, "compile", k, "--out", tmp_path, "--seeds", 4)
        assert r.returncode == 0
        assert (tmp_path / (k + ".agx3s")).read_text() == a


# ---------------------------------------------------------------- the lanes really diverge
def divergence_over_seeds(prog, s0, seeds):
    """-> (Div totals, number of seeds with a partial push / break, per-simdgroup trip counts seen)"""
    tot = Div()
    seeds_div = 0
    for sd in seeds:
        d = Div()
        from test_s1_common import kernel_of
        from tools.agx3c.interp import runner
        runner.run_kernel(kernel_of(s0, sd), strict=False, prog=prog, trace=d)
        if d.partial:
            seeds_div += 1
        for op, v in d.partial.items():
            tot.partial[op] += v
        for op, v in d.full.items():
            tot.full[op] += v
        for op, v in d.empty.items():
            tot.empty[op] += v
    return tot, seeds_div


@pytest.mark.parametrize("k", ["k08", "k09", "k11"])
def test_the_seed_set_makes_lanes_diverge(agx3c_bin, s0dump, k):
    """at a control-flow instruction the active lanes of a simdgroup were split (some stayed, some did not): measured on the
    interpreter's mask trace for the S0 seed set. Covers the `if` pushes (k08, k09) and the loop breaks (k11)."""
    text, _d, _r = compile_k(agx3c_bin, k)
    prog = textasm.load(text)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    tot, seeds_div = divergence_over_seeds(prog, s0, s0["seeds"][:NSEEDS])
    print("%s: seeds with a split mask %d of %d; split / all stay / none stay: %s / %s / %s"
          % (k, seeds_div, NSEEDS, dict(tot.partial), dict(tot.full), dict(tot.empty)))
    assert sum(tot.partial.values()) > 0 and seeds_div >= NSEEDS // 2
    # (the all-lanes and no-lane cases cannot come from random words: test_if_taken_by_all_none_or_some_lanes crafts them)


def test_k10_is_uniform_by_design(agx3c_bin, s0dump):
    """k10's loop has a trip count of 8 for every lane: nothing diverges, and that is asserted so that nobody counts k10 as a divergence
    test. Divergent trip counts (0, 1, many) are covered by k11 (n = a & 7) and by x06 / x09 / x12 (tests/test_s2_extra.py)."""
    text, _d, _r = compile_k(agx3c_bin, "k10")
    prog = textasm.load(text)
    s0 = json.loads((s0dump / "k10.json").read_text())
    tot, seeds_div = divergence_over_seeds(prog, s0, s0["seeds"][:20])
    assert seeds_div == 0 and not tot.partial


def test_k11_seed_set_has_trip_counts_zero_one_and_many(s0dump):
    """n = a & 7 per lane: the seed set has simdgroups whose lanes run 0, 1 and many (>= 4) trips at the same time"""
    s0 = json.loads((s0dump / "k11.json").read_text())
    mixed = 0
    for sd in s0["seeds"][:NSEEDS]:
        for g in (0, 32):
            ns = [sd["inp"][g + j] & 7 for j in range(32)]
            if 0 in ns and ns.count(1) and any(n >= 4 for n in ns):
                mixed += 1
    assert mixed >= NSEEDS // 4, mixed


REFS = {
    "k08": lambda a: [(x + 1) & M if x > 5 else SENT for x in a],
    "k09": lambda a: [(((x * 7) if x & 1 else (x - 3)) & M) ^ i for i, x in enumerate(a)],
}


@pytest.mark.parametrize("k", ["k08", "k09"])
@pytest.mark.parametrize("case", ["all_lanes_take", "no_lane_takes", "first_simdgroup_only", "alternate"])
def test_if_taken_by_all_none_or_some_lanes(agx3c_bin, k, case):
    """crafted inputs (the S0 seeds cannot make an if taken by no lane): the then arm runs with a full mask, with an empty mask
    (the push keeps nobody), for one simdgroup but not the other, and alternately; the masked arm must not write the other lanes' words"""
    text, _d, _r = compile_k(agx3c_bin, k)
    prog = textasm.load(text)
    big, small = 0x1234567 | 1, 2          # take: a > 5 and odd; not taken: a <= 5 and even
    inp = {"all_lanes_take": [big] * 64, "no_lane_takes": [small] * 64,
           "first_simdgroup_only": [big] * 32 + [small] * 32, "alternate": [big if i & 1 else small for i in range(64)]}[case]
    m, out = run_words(prog, inp, nout=64)
    assert out[:64] == REFS[k](inp[:64]), (k, case)
    assert all(w == SENT for w in out[64:])
    assert not m.violations


# ---------------------------------------------------------------- k12: refused by default, an experiment with --unproven
def test_k12_refused_by_default(agx3c_bin):
    r = run_bin(agx3c_bin, "compile", "k12")
    assert r.returncode == 1
    assert "unsupported: loop nested in a loop" in r.stderr and "E6" in r.stderr
    assert "Assertion" not in r.stderr and "Segmentation" not in r.stderr


def test_k12_unproven_variant_is_flagged_and_matches_the_reference(agx3c_bin, s0dump):
    text, _d, r = compile_k(agx3c_bin, "k12", "--unproven")
    assert r.returncode == 0, r.stderr
    assert "; UNPROVEN" in text
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    s0 = json.loads((s0dump / "k12.json").read_text())
    div = Div()
    for sd in s0["seeds"][:NSEEDS]:
        m, out = run_seed(prog, s0, sd, strict=True)
        exp = sd["expw"]
        assert out[:len(exp)] == exp, "k12 seed %d" % sd["seed"]
        assert all(w == SENT for w in out[len(exp):])
        assert not m.violations
    from test_s1_common import kernel_of
    from tools.agx3c.interp import runner
    for sd in s0["seeds"][:20]:
        runner.run_kernel(kernel_of(s0, sd), strict=False, prog=prog, trace=div)
    assert sum(div.partial.values()) > 0

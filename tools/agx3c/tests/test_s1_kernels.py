# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S1 exit criteria (design D7): k01..k07 compile; the interpreter, running the emitted listing with strict last-use
checking, is bit-equal to the C reference on the S0 seed set (200 seeds x 64 lanes); the last-use lint, the strict
interpreter and the back end's own validators report nothing; k08..k11 compile since S2 and k12 is refused cleanly (see test_control_flow_kernels_since_s2)."""
import json

import pytest

from test_s1_common import (CF_KERNELS, NSEEDS, S1_KERNELS, agx3c_bin, compile_kernel, run_bin, run_seed,  # noqa: F401
                            s0dump, write_listing)
from tools.agx3c.interp import ktab, lastuse, textasm


@pytest.mark.parametrize("k", S1_KERNELS)
def test_compiles(agx3c_bin, k):
    text, d, r = compile_kernel(agx3c_bin, k)
    assert r.returncode == 0, r.stderr
    assert text.splitlines()[0].startswith("; agx3c S1 " + k)
    assert text.rstrip().endswith("op706 #0x0")
    assert d["name"] == k and d["layout"] == "ktab" and d["bytes"] is None
    assert d["info"]["frame_words"] == 0 and d["info"]["tgmem_bytes"] == 0 and d["info"]["code_len"] is None
    assert d["info"]["num_gprs"] <= 126


@pytest.mark.parametrize("k", S1_KERNELS)
def test_interpreter_equals_reference_strict(agx3c_bin, s0dump, k):
    """200 seeds x 64 lanes, bit-exact (no ulp slack even for the float kernels), nothing stray, no read after a last-use read"""
    text, _d, r = compile_kernel(agx3c_bin, k)
    assert r.returncode == 0, r.stderr
    prog = textasm.load(text)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    assert len(s0["seeds"]) >= NSEEDS
    for sd in s0["seeds"][:NSEEDS]:
        m, out = run_seed(prog, s0, sd, strict=True)
        exp = sd["expw"]
        assert out[:len(exp)] == exp, "%s seed %d: words differ at %s" % (
            k, sd["seed"], [(i, hex(out[i]), hex(exp[i])) for i in range(len(exp)) if out[i] != exp[i]][:4])
        assert all(w == ktab.SENTINEL for w in out[len(exp):]), "%s seed %d: stray write" % (k, sd["seed"])
        assert not m.violations, "%s seed %d: %s" % (k, sd["seed"], m.violations[:2])


@pytest.mark.parametrize("k", S1_KERNELS)
def test_lastuse_lint_clean(agx3c_bin, k):
    text, _d, _r = compile_kernel(agx3c_bin, k)
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    t = lastuse.jump_target_by_offset(prog)
    assert lastuse.renormalise(prog, t) == []          # no #0x10 on a read that is followed by another read
    # the converse: the final read of every value (half) carries #0x10
    succ = lastuse.successors(prog, t)
    rw, lo = lastuse.liveness(prog, succ)
    for i, ins in enumerate(prog):
        for _oi, hs, mi in rw[i][0]:
            m = lastuse.mod_of(ins, mi)
            assert bool(m & 0x10) == lastuse.is_last(rw[i], lo[i], hs), "%s: instruction %d (%s): modifier %#x" % (k, i, ins.text(), m)


@pytest.mark.parametrize("k", S1_KERNELS)
def test_backend_validators_accept_the_listing(agx3c_bin, k):
    compile_kernel(agx3c_bin, k)
    from test_s1_common import SCRATCH
    r = run_bin(agx3c_bin, "validate", SCRATCH / (k + ".agx3s"), "--waits")
    assert r.returncode == 0 and "valid" in r.stdout, r.stdout + r.stderr


def test_compile_is_deterministic(agx3c_bin, tmp_path):
    a, _, _ = compile_kernel(agx3c_bin, "k03")
    r = run_bin(agx3c_bin, "compile", "k03", "--out", tmp_path, "--seeds", 4)
    assert r.returncode == 0
    assert (tmp_path / "k03.agx3s").read_text() == a


@pytest.mark.parametrize("k", S1_KERNELS)
def test_json_matches_s0_dump(agx3c_bin, s0dump, k):
    """the hand-over json carries the S0 seeds' inputs and expected words (the input generator is a copy: it must not drift)"""
    _text, d, _r = compile_kernel(agx3c_bin, k)
    s0 = json.loads((s0dump / (k + ".json")).read_text())
    assert d["info"]["nbuf"] == s0["nbuf"] and d["cfg"]["nout"] == s0["nout"] and d["cfg"]["nin"] == s0["nin"]
    assert [b["slot"] for b in d["buffers"]] == [b["slot"] for b in s0["buffers"]]
    assert d["local"] == s0["local"] and d["groups"] == s0["grid"] and d["fk"] == s0["fk"]
    assert d["seeds"] == s0["seeds"][:len(d["seeds"])]
    assert d["inp"] == s0["seeds"][0]["inp"] and d["expw"] == s0["seeds"][0]["expw"]     # table-entry field names, seed 0
    assert d.get("xin") == s0["seeds"][0].get("xin")


@pytest.mark.parametrize("k", CF_KERNELS)
def test_control_flow_kernels_since_s2(agx3c_bin, k):
    """S1 refused k08..k12 with "unsupported: control flow". Since S2 k08..k11 compile; k12 (a loop inside a loop) is refused
    cleanly because no hardware-passed kernel nests loop scopes (the open-questions list E6; tests/test_s2_*.py cover the details)"""
    r = run_bin(agx3c_bin, "compile", k)
    assert "Assertion" not in r.stderr and "Segmentation" not in r.stderr
    if k == "k12":
        assert r.returncode == 1                 # an error exit, not a signal or an abort
        assert "unsupported: loop nested in a loop" in r.stderr
    else:
        assert r.returncode == 0, r.stderr


def test_unknown_kernel_is_an_error(agx3c_bin):
    assert run_bin(agx3c_bin, "compile", "k99").returncode == 2


def test_the_test_has_teeth(agx3c_bin, s0dump):
    """a read of a still-needed value marked #0x10 must be caught (strict interpreter, lint and output) and a wrong
    instruction must fail the comparison"""
    text, _d, _r = compile_kernel(agx3c_bin, "k03")
    s0 = json.loads((s0dump / "k03.json").read_text())
    lines = text.splitlines()
    bad = [l.replace("R1, #0x20,", "R1, #0x10,", 1) if l.startswith("op11757") else l for l in lines]
    assert bad != lines
    prog = textasm.load("\n".join(bad))
    assert lastuse.lint(prog) != []
    m, out = run_seed(prog, s0, s0["seeds"][0], strict=True)
    assert m.violations
    assert out[:64] != s0["seeds"][0]["expw"]
    wrong = [l.replace("op14496", "op443") for l in lines]
    prog = textasm.load("\n".join(wrong))
    _m, out = run_seed(prog, s0, s0["seeds"][0], strict=False)
    assert out[:64] != s0["seeds"][0]["expw"]

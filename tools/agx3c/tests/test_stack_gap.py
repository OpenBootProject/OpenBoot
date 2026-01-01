# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""k25 (hardware FAIL 2026-11-21, k25-debug-report.md): a stack reload 1 instruction after the store of the same word returned the
word's PREVIOUS content on the device. Hardware: distance 1 fails (k25), 5 passes (k23); 2..4 unknown and treated as unsafe until the hardware ladder answers (ST_LD_GAP = 4).

(a) the spill validator rejects a reload <= 4 instructions after its web's store, accepts 5, accepts forwarding; the compiler's own forwarding is what keeps its output valid
(b) the interpreter's `stack_lag` device model reproduces k6 k25 seed 0 (got[1] 0x7b56e88a, got[2] 0x6350654e, got[4] 0xd88ec5a2, 116 of 128 wrong) and leaves every other k6 kernel correct for lag 1..4
(c) no compiled kernel (k set, glsl set, peephole / skip / unproven variants, fuzz programs) contains such a pair: statically in listing order, and dynamically (strict interpreter, which
    also sees pairs across block boundaries and loop back edges)
The k6 goldens are NOT rewritten (their bytes ran on hardware): the old k25 listing is kept as the negative control, k25 and k26 are the only kernels whose listing changes."""
import json
import os
import re
import subprocess
from pathlib import Path

import pytest

from test_s6_common import SCRATCH, agx3c_bin, compile_k, lines_of, run_bin, write  # noqa: F401
from test_s6_negative import RLD, STORE_OUT, interp, validate, vreload, vstore
from tools.agx3c import fuzz7
from tools.agx3c.interp import ktab, runner, stackgap, textasm
from tools.agx3c.interp.machine import Machine, StackViolation

K6 = Path("./scratch/agxgen/k6")
need_k6 = pytest.mark.skipif(not (K6 / "README.md").exists(), reason="k6 not generated")
K6_LISTINGS = sorted(K6.glob("*/*.agx3s"))
FILL = "op12715 R3, #0x0, #0x7"


def _filled(n):
    """store of web 0 at word 1, n-1 filler instructions, reload: reload distance n"""
    return ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0)] + [FILL] * (n - 1) + [vreload(2, "0x2", 0), STORE_OUT, "op706 #0x0"]


# ------------------------------------------------------------------------------------------------------------------ (a)
@pytest.mark.parametrize("dist", [1, 2, 3, 4])
def test_a_validator_rejects_a_reload_within_the_gap(agx3c_bin, dist):
    rc, msg = validate(agx3c_bin, _filled(dist), "gap%d.agx3s" % dist)
    assert rc == 1 and "after its store" in msg and ("%d instruction(s)" % dist) in msg, msg


def test_a_validator_accepts_distance_5_the_k23_distance(agx3c_bin):
    rc, msg = validate(agx3c_bin, _filled(5), "gap5.agx3s")
    assert rc == 0 and "valid" in msg, msg


def test_a_validator_accepts_the_value_read_from_its_register_right_after_its_store(agx3c_bin):
    """forwarding: the reader of the spilled value takes the register (the store reads its register at issue); the old rule refused any register read of a spilled web"""
    lines = ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0), "op11079 R2, #0x0, #0x1, R0, #0x0", STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, lines, "fwd.agx3s")
    assert rc == 0, msg
    far = ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0)] + [FILL] * 30 + ["op11079 R2, #0x0, #0x1, R0, #0x0", STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, far, "fwd_far.agx3s")
    assert rc == 1 and "read from a register" in msg, msg          # far from its store a register read of a spilled web stays an error


def test_a_stack_gap_switch_moves_the_limit(agx3c_bin):
    rc, msg = validate(agx3c_bin, _filled(3), "gap3.agx3s")
    assert rc == 1
    p = write("gap3b.agx3s", lines_of(*_filled(3)))
    r = run_bin(agx3c_bin, "--stack-gap=2", "spill-validate", p)
    assert r.returncode == 0, r.stdout + r.stderr          # lowered to 2 (once the hardware ladder passes distance 3) distance 3 is allowed
    r = run_bin(agx3c_bin, "--stack-gap=2", "spill-validate", write("gap2b.agx3s", lines_of(*_filled(2))))
    assert r.returncode == 1


def test_a_the_compiler_without_forwarding_is_refused_by_its_own_validator(agx3c_bin):
    """--test-no-forward = the compiler before the fix: k25 gets its store and reload next to each other and the validator refuses it"""
    r = run_bin(agx3c_bin, "compile", "k25", "--ra-policy=compact", "--test-no-forward", "--out", SCRATCH, "--seeds", 1)
    assert r.returncode != 0 and "after its store" in r.stdout + r.stderr, r.stdout + r.stderr
    text, d, r = compile_k(agx3c_bin, "k25", "--ra-policy=compact", seeds=4)
    assert text is not None and stackgap.min_distance(text) is None or stackgap.min_distance(text) > 4


@need_k6
def test_a_the_k6_k25_listing_is_rejected():
    """the listing that ran on hardware and failed: static distance 1 (op615 at 1, op14982 at 2), and the strict interpreter reports it"""
    text = (K6 / "compact" / "k25.agx3s").read_text()
    assert stackgap.min_distance(text) == 1
    d = json.loads((K6 / "compact" / "k25.json").read_text())
    m, _got = _run(text, d, d["seeds"][0], strict=True)
    st = [v for v in m.violations if isinstance(v, StackViolation) and "instruction(s) after the store" in v.why]
    assert st and "reload 1 instruction(s)" in st[0].why and m.stack_min == 1


@need_k6
def test_a_k6_distances_are_what_the_report_says():
    """store -> reload distance per k6 listing (static): only k23 (5), k24 (269), k25 (1), k26 (3) have a pair at all"""
    got = {"%s/%s" % (p.parent.name, p.stem): stackgap.min_distance(p.read_text()) for p in K6_LISTINGS}
    assert {k: v for k, v in got.items() if v is not None} == {"compact/k23": 5, "compact/k24": 269, "compact/k25": 1, "compact/k26": 3}


# ------------------------------------------------------------------------------------------------------------------ (b)
def _run(text, d, sd, strict=False, lag=0, gap=None):
    c = d["cfg"]
    cfg = ktab.Cfg(grid=tuple(c["grid"]), local=tuple(c["local"]), tgmem=c["tgmem"], w0bits=0, nbuf=c["nbuf"], nin=c["nin"], nout=c["nout"], ninit=len(c.get("init", [])),
                   init=list(c.get("init", [])), slot_off={int(a): b for a, b in c["slot_off"].items()}, xin={int(a): b for a, b in sd.get("xin", {}).items()},
                   frame=c.get("frame", 0), rawmask=c.get("rawmask", 0), raw={int(a): b for a, b in sd.get("raw", {}).items()})
    k = ktab.Kernel(0, d["name"], 0, d["fk"], b"", sd["inp"], sd["expw"], cfg)
    m = runner.setup(k, strict=strict, prog=textasm.load(text))
    m.stack_lag = lag
    if gap is not None:
        m.stack_gap = gap
    m.run()
    return m, runner.out_words(m, m.out_words)[:c["nout"]]


@need_k6
@pytest.mark.parametrize("lag", [1, 2, 3, 4])
def test_b_stack_lag_reproduces_k6_k25_seed0(lag):
    text = (K6 / "compact" / "k25.agx3s").read_text()
    d = json.loads((K6 / "compact" / "k25.json").read_text())
    sd = d["seeds"][0]
    _m, got = _run(text, d, sd, lag=lag)
    exp = sd["expw"]
    wrong = [i for i in range(len(exp)) if got[i] != exp[i]]
    assert (got[1], got[2], got[4]) == (0x7b56e88a, 0x6350654e, 0xd88ec5a2)
    assert got[0] == exp[0] and got[3] == exp[3] and len(wrong) == 116, len(wrong)


@need_k6
def test_b_stack_lag_off_computes_k25_right():
    text = (K6 / "compact" / "k25.agx3s").read_text()
    d = json.loads((K6 / "compact" / "k25.json").read_text())
    for sd in d["seeds"]:
        assert _run(text, d, sd, lag=0)[1] == sd["expw"]


@need_k6
@pytest.mark.parametrize("p", [p for p in K6_LISTINGS if p.stem != "k25" or p.parent.name != "compact"], ids=lambda p: "%s/%s" % (p.parent.name, p.stem))
def test_b_stack_lag_leaves_every_other_k6_kernel_correct(p):
    if stackgap.min_distance(p.read_text()) is None:
        pytest.skip("no stack pair: the lag cannot matter")
    text = p.read_text()
    d = json.loads(p.with_suffix(".json").read_text())
    for lag in (1, 2, 3, 4):
        for sd in d["seeds"]:
            _m, got = _run(text, d, sd, lag=lag)
            assert got == sd["expw"], (p, lag, sd["seed"])


@need_k6
def test_b_the_no_stack_k6_kernels_are_unaffected_by_construction():
    """a kernel without a stack store cannot see the lag: count them so the previous test's skips are visible"""
    n = sum(1 for p in K6_LISTINGS if stackgap.min_distance(p.read_text()) is None)
    assert n == len(K6_LISTINGS) - 4


# ------------------------------------------------------------------------------------------------------------------ (c)
KS = ["k%02d" % i for i in range(1, 31) if i != 12]


def _static_ok(text):
    d = stackgap.min_distance(text)
    return d is None or d > stackgap.GAP


@pytest.mark.parametrize("k", KS)
def test_c_compiled_k_kernels_have_no_pair_within_the_gap(agx3c_bin, k):
    text, d, r = compile_k(agx3c_bin, k, "--ra-policy=compact", seeds=4)
    assert text is not None, r.stdout + r.stderr
    assert _static_ok(text), (k, stackgap.pairs(text)[:3])
    prog = textasm.load(text)
    for sd in d["seeds"]:
        m, got = _run(text, d, sd, strict=True)
        assert got == sd["expw"] and not m.violations, (k, sd["seed"], m.violations[:1])
        # the device model with the full lag must not change anything either (the pairs left are >= 5 apart)
        assert _run(text, d, sd, lag=4)[1] == sd["expw"], (k, sd["seed"])
        assert m.stack_min > stackgap.GAP


@pytest.mark.parametrize("flag", ["--ra-limit=8", "--ra-limit=6", "--ra-limit=5", "--ra-limit=4"])
@pytest.mark.parametrize("k", ["k16", "k25", "k24", "k26", "k13", "k20"])
def test_c_spilling_kernels_under_small_register_limits(agx3c_bin, k, flag):
    text, d, r = compile_k(agx3c_bin, k, flag, "--ra-policy=compact", seeds=2)
    if text is None:
        pytest.skip("not compilable at this limit: %s" % (r.stdout + r.stderr).strip()[-80:])
    assert _static_ok(text), (k, flag, stackgap.pairs(text)[:3])
    for sd in d["seeds"]:
        m, got = _run(text, d, sd, strict=True, lag=4)
        assert got == sd["expw"] and not m.violations, (k, flag, m.violations[:1])


def test_c_glsl_set_has_no_pair_within_the_gap():
    from tools.agx3c import glsl as G
    from tools.agx3c.asm import k6 as K6M
    n = 0
    for setname, kind, names, flags in K6M.SETS:
        if kind != "glsl":
            continue
        for nm in names:
            d = SCRATCH / "gap_glsl" / setname
            d.mkdir(parents=True, exist_ok=True)
            st, msg, name = G.compile_glsl(os.path.join(K6M.GL, nm + ".comp"), str(d), 4, extra=list(flags))
            if st != "ok":
                continue
            text = (d / (name + ".agx3s")).read_text()
            assert _static_ok(text), (nm, stackgap.pairs(text)[:2])
            assert fuzz7.check_one(str(d / (name + ".json")), 4) is None, nm
            n += 1
    assert n >= 14


@pytest.mark.parametrize("cmd,flags", [("fuzz7", ["--ra-limit=10"]), ("fuzz8", ["--ra-limit=10"]), ("fuzz7", []), ("fuzz8", ["--precedent=replay", "--ra-limit=8"])])
def test_c_fuzz_programs_have_no_pair_within_the_gap(agx3c_bin, cmd, flags):
    d = SCRATCH / "gap_fuzz" / (cmd + "_".join(f.strip("-") for f in flags))
    d.mkdir(parents=True, exist_ok=True)
    r = subprocess.run([str(agx3c_bin), *flags, cmd, "--from", "0", "--count", "120", "--seeds", "2", "--out", str(d)], capture_output=True, text=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
    lines = [ln for ln in r.stdout.splitlines() if re.match(r"fz\d*_", ln)]
    ok = [ln.split(":")[0] for ln in lines if ": ok," in ln]
    assert len(lines) == 120 and len(ok) >= 50, (len(lines), len(ok), r.stderr[-300:])
    spilled = 0
    for n in ok:
        text = (d / (n + ".agx3s")).read_text()
        assert _static_ok(text), (n, stackgap.pairs(text)[:2])
        assert fuzz7.check_one(str(d / (n + ".json")), 2) is None, n          # strict mode: block-crossing pairs are violations
        spilled += "op615" in text
    print("%s %s: %d compiled, %d with stack code" % (cmd, flags, len(ok), spilled))
    if flags:
        assert spilled > 0


# ---------------------------------------------------------------------------------------------------------------- new vs k6
@need_k6
def test_k25_and_k26_are_the_only_compact_kernels_whose_listing_differs_from_k6(agx3c_bin):
    """k6's bytes ran on hardware, its files are not rewritten. The fix changes exactly the kernels whose reload stood within the gap of its store: k25 (distance 1, FAIL on hardware) and
    k26 (distance 3: the store/reload pairs are forwarded and the allocation shifts). Every other compact k6 listing and json is reproduced byte for byte."""
    diff = []
    for k in KS:
        text, d, r = compile_k(agx3c_bin, k, "--ra-policy=compact", seeds=4)
        if (K6 / "compact" / (k + ".agx3s")).read_text() != text:
            diff.append(k)
    assert diff == ["k25", "k26"], diff


@need_k6
def test_k6_k25_listing_has_the_store_next_to_its_reload_and_the_new_one_not(agx3c_bin):
    old = (K6 / "compact" / "k25.agx3s").read_text().splitlines()
    new, _d, _r = compile_k(agx3c_bin, "k25", "--ra-policy=compact", seeds=4)
    assert old[5].startswith("op615 #0x2,") and old[6].startswith("op14982 R0, #0x800000, #0x2,")
    assert "op14982 R0, #0x800000, #0x2," not in "\n".join(new.splitlines()[4:8])
    assert re.search(r"^op615 #0x2, #0x0, #0x81700000, R0, #0x0 ", new, re.M)       # the forwarded store carries #0x0: #0x20 (near) has no hardware precedent, #0x10 would drop a register that is read again

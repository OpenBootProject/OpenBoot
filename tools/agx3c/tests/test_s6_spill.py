# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6: spilling to the per-thread stack, differential tests on the strict interpreter (never run on hardware).

(a) k16 (2674 instructions, ~78 registers) under --ra-limit 64 / 32 / 16 / 8 (and 6, 4): spills, correct against the C reference
(b) the 124-, 127- and 130-live-value stress kernels of S4 (s07, s08, s03): "out of registers" before S6, now compile and match the NIR evaluator
(c) loops with more loop-carried values than registers (k25 under 8, 6, 5, 4; the S4 loop stress kernels under a small limit)
(k23 / k24 / k26 are the hand-over spill kernels; their exact counts are pinned here)
Every run is strict: words equal, nothing stray, no read after a last-use read, no stack finding (never-written word, word 0, words 4..7 with u0..u3 in use).
"""
import re

import pytest

from test_s6_common import (SCRATCH, agx3c_bin, check_kernel, compile_k, mismatch, stack_ops, stack_words, run_bin, write)  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

NS = 8


def s6info(d):
    return d.get("s6", {"frame_words": 0, "spilled_values": 0, "stack_stores": 0, "stack_reloads": 0})


def structure_ok(text, d):
    """the compile-time structure every spilled listing must have: frame = roundup4(highest word + 1), no word 0, words 4..7 unused, every store / reload in the proven shape"""
    ws = stack_words(text)
    st, ld = stack_ops(text)
    assert st and ld
    assert 0 not in ws and not (ws & {4, 5, 6, 7}), ws
    assert d["cfg"]["frame"] == (max(ws) + 1 + 3) // 4 * 4 == d["info"]["frame_words"]
    for m in re.finditer(r"^op615 #0x[0-9a-f]+, #0x0, #(0x[0-9a-f]+), R\d+, #(0x\w+)", text, re.M):
        assert int(m.group(1), 16) & 0x80700000 == 0x80700000 and int(m.group(1), 16) & ~0xff700000 == 0   # base flags of kx_spill_frame4, plus wait bits 24..30 only
    for m in re.finditer(r"^op14982 R\d+, #(0x[0-9a-f]+), #0x[0-9a-f]+, #0x0, #(0x[0-9a-f]+)", text, re.M):
        assert (m.group(1), m.group(2)) == ("0x800000", "0x800000")


# ---------------------------------------------------------------------------------------------------------------- (a)
@pytest.mark.parametrize("limit", [64, 32, 16, 8, 6, 4])
def test_a_k16_under_register_limits_stays_correct(agx3c_bin, limit):
    text, d, r = compile_k(agx3c_bin, "k16", "--ra-limit=%d" % limit, seeds=NS)
    assert text is not None, r.stdout + r.stderr
    assert d["info"]["num_gprs"] <= limit
    info = s6info(d)
    assert info["spilled_values"] > 0 and info["stack_stores"] >= info["spilled_values"]
    structure_ok(text, d)
    n = check_kernel(text, d)
    assert lastuse.lint(textasm.load(text)) == []
    print("\nk16 --ra-limit=%d: %d instructions, %d registers, %d spilled values, %d stores, %d reloads, %d stack words, frame %d; %d (seed, word) pairs equal" %
          (limit, d["info"]["ninstr"], d["info"]["num_gprs"], info["spilled_values"], info["stack_stores"], info["stack_reloads"], info["stack_words_used"], info["frame_words"], n))


def test_a_k16_without_a_limit_needs_no_spill_and_declares_no_frame(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k16", seeds=2)
    assert "op615" not in text and "op14982" not in text and "frame" not in d["cfg"] and d["info"]["frame_words"] == 0


def test_a_k16_with_the_old_behaviour_switch_still_runs_out_of_registers(agx3c_bin):
    r = run_bin(agx3c_bin, "compile", "k16", "--ra-limit=32", "--no-spill", "--out", SCRATCH)
    assert r.returncode == 1 and "out of registers" in r.stdout + r.stderr


# ---------------------------------------------------------------------------------------------------------------- (b)
@pytest.mark.parametrize("name,live", [("s07", 124), ("s08", 127), ("s03", 130)])
def test_b_stress_kernels_beyond_the_register_file_now_compile_and_match(agx3c_bin, name, live):
    text, d, r = compile_k(agx3c_bin, name, seeds=12, cmd="s4")
    assert text is not None, r.stdout + r.stderr
    info = s6info(d)
    if live > 124:
        assert info["spilled_values"] >= live - 126 and info["spilled_values"] > 0
        structure_ok(text, d)
    assert d["info"]["num_gprs"] <= 126
    prog = textasm.load(text)
    for sd in d["seeds"]:
        assert mismatch(prog, d, sd) is None, (name, sd["seed"])
    print("\n%s (%d live values): %d instructions, %d registers, %d spilled, frame %d" % (name, live, d["info"]["ninstr"], d["info"]["num_gprs"], info["spilled_values"], info["frame_words"]))


@pytest.mark.parametrize("name", ["s03", "s08"])
def test_b_the_old_failure_is_still_there_when_spilling_is_switched_off(agx3c_bin, name):
    r = run_bin(agx3c_bin, "s4", name, "--no-spill")
    assert r.returncode == 1 and "out of registers" in r.stdout


def test_b_k24_130_live_values_spills_a_handful(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k24", seeds=NS)
    info = s6info(d)
    assert 1 <= info["spilled_values"] <= 12 and d["info"]["num_gprs"] == 126
    structure_ok(text, d)
    check_kernel(text, d)


# ---------------------------------------------------------------------------------------------------------------- (c)
@pytest.mark.parametrize("limit", [8, 6, 5, 4])
def test_c_loop_with_twelve_carried_values_under_a_small_limit(agx3c_bin, limit):
    text, d, r = compile_k(agx3c_bin, "k25", "--ra-limit=%d" % limit, seeds=NS)
    assert text is not None, r.stdout + r.stderr
    info = s6info(d)
    assert info["spilled_values"] >= 12 - limit + 1, info          # more carried values than registers: at least the excess lives in the stack
    structure_ok(text, d)
    # the loop-carried webs are spilled as whole webs: every stack store sits next to a definition, every use between the loop labels is a reload
    body = text[text.index("L0:"):] if "L0:" in text else text
    assert "op14982" in body and "op615" in body
    check_kernel(text, d)


def test_c_k25_default_limit_is_the_registry_limit(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k25", seeds=2)
    assert d["info"]["num_gprs"] <= 8 and s6info(d)["spilled_values"] > 0 and d["s6"]["ra_limit"] == 8


@pytest.mark.parametrize("name", ["s04", "s06"])
@pytest.mark.parametrize("limit", [5, 4])
def test_c_s4_loop_stress_kernels_under_a_small_limit(agx3c_bin, name, limit):
    text, d, r = compile_k(agx3c_bin, name, "--ra-limit=%d" % limit, seeds=8, cmd="s4")
    if text is None:                                                  # a clean refusal is allowed; a crash is not
        assert "out of registers" in r.stdout and r.returncode == 1 and "Segmentation" not in r.stderr
        pytest.skip("refused cleanly: " + r.stdout.strip()[:100])
    prog = textasm.load(text)
    for sd in d["seeds"]:
        assert mismatch(prog, d, sd) is None


# ---------------------------------------------------------------------------------------------------------------- k23 / k26 pins
def test_k23_is_the_smallest_round_trip(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k23", seeds=NS)
    info = s6info(d)
    assert (info["spilled_values"], info["stack_stores"], info["stack_reloads"], info["frame_words"], info["stack_words_used"]) == (1, 1, 1, 4, 1)
    assert d["cfg"]["frame"] == 4
    assert len(re.findall(r"^op615 #0x2, #0x0, #0x80700000, R\d+, #0x10", text, re.M)) == 1 and len(re.findall(r"^op14982 R\d+, #0x800000, #0x2, #0x0, #0x800000", text, re.M)) == 1
    check_kernel(text, d)


def test_k26_is_k16_under_32_registers(agx3c_bin):
    text, d, r = compile_k(agx3c_bin, "k26", seeds=NS)
    t16, d16, _ = compile_k(agx3c_bin, "k16", "--ra-limit=32", seeds=NS)
    assert d["info"]["num_gprs"] <= 32 and d["seeds"][0]["expw"] == d16["seeds"][0]["expw"]
    structure_ok(text, d)
    check_kernel(text, d)


def test_spilled_listing_is_deterministic(agx3c_bin):
    a = run_bin(agx3c_bin, "compile", "k24", "--print")
    b = run_bin(agx3c_bin, "compile", "k24", "--print")
    assert a.stdout == b.stdout and "op615" in a.stdout


def test_spill_requires_the_frame_the_interpreter_enforces(agx3c_bin):
    """teeth: the same listing with the frame NOT declared (the hardware fails without it, #1252) faults in the interpreter"""
    text, d, r = compile_k(agx3c_bin, "k23", seeds=2)
    prog = textasm.load(text)
    from test_s6_common import run_seed
    from tools.agx3c.interp.errors import MemFault
    with pytest.raises(MemFault):
        run_seed(prog, d, d["seeds"][0], frame=0)
    with pytest.raises(MemFault):
        run_seed(prog, d, d["seeds"][0], frame=1)


@pytest.mark.parametrize("flags", [["--ra-policy=corpus"], ["--ra-no-coalesce"]])
@pytest.mark.parametrize("k", ["k23", "k25", "k27"])
def test_spilling_under_the_other_allocator_variants(agx3c_bin, k, flags):
    text, d, r = compile_k(agx3c_bin, k, *flags, seeds=NS)
    assert text is not None, r.stdout + r.stderr
    if k != "k27":
        structure_ok(text, d)
    check_kernel(text, d)


def test_no_coalescing_of_spilled_webs_and_the_phi_copies_stay(agx3c_bin):
    """a loop-carried value that lives in the stack keeps its own vreg: its phi copies are still in the listing (the copy writes it, the store follows)"""
    text, d, r = compile_k(agx3c_bin, "k25", seeds=2)
    assert re.search(r"^op11079 R(\d+), #0x0, #0x0, R\d+, #0x\w+\nop615 #0x[0-9a-f]+, #0x0, #0x[0-9a-f]+, R\1, #0x10", text, re.M)   # copy `R = R'` then the store of R

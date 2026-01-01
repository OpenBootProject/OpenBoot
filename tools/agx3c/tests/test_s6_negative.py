# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6 negative tests: the spill validator (`agx3c spill-validate FILE`: `frame N` directive, `; web N` comments, vreg = register number, `block` / `succ` for paths) rejects
hand-made listings that read a slot outside the frame, reuse a live slot, use words 4..7 while u0..u3 are live, read a word that is not written on every path, declare the wrong
frame size, use an odd slot or word 0, or read a spilled value from a register; and the interpreter, given the same stack code anyway, faults / flags / miscomputes.
Compile-time teeth: the deliberate-misallocation hooks make the validator refuse a real kernel, and with the validator off the interpreter finds it."""
import pytest

from test_s6_common import SCRATCH, agx3c_bin, check_kernel, compile_k, lines_of, run_bin, run_seed, write  # noqa: F401
from tools.agx3c.interp import ktab, runner, textasm
from tools.agx3c.interp.errors import MemFault, Undefined
from tools.agx3c.interp.machine import StackViolation

RLD = "op14980 R1, #0x100000, SR_TP_IN_GRID_X, #0x0"
STORE_OUT = "op17333 R2, #0x81000010, #0x20000812, U2/8, #0x0, R1, #0x10, #0x0, #0x4"


def vstore(slot, reg, web, mod="#0x0"):
    return "op615 #%s, #0x0, #0x80700000, R%d, %s ; web %d" % (slot, reg, mod, web)


def vreload(dst, slot, web):
    return "op14982 R%d, #0x800000, #%s, #0x0, #0x800000 ; web %d" % (dst, slot, web)


def validate(binary, lines, name="neg.agx3s"):
    p = write(name, lines_of(*lines))
    r = run_bin(binary, "spill-validate", p)
    return r.returncode, (r.stdout + r.stderr)


def interp(lines, expect_out=None, strict=True):
    """run the hand-made listing with its `frame N` on the strict interpreter; -> (machine, out words) (exceptions propagate)"""
    frame = 0
    body = []
    for ln in lines:
        if ln.startswith("frame "):
            frame = int(ln.split()[1])
        elif ln.strip() not in ("block",) and not ln.startswith("succ "):
            body.append(ln)
    prog = textasm.load(body)
    cfg = ktab.Cfg(grid=(32, 1, 1), local=(32, 1, 1), nin=64, nout=32, frame=frame)
    k = ktab.Kernel(0, "t", 0, 0, b"", list(range(64)), [0] * 32, cfg)
    m, out = runner.run_kernel(k, strict=strict, prog=prog)
    return m, out[:32]


PAD = ["op12715 R3, #0x0, #0x7"] * 4          # k25 (hardware FAIL 2026-11-21): a reload must stand >= 5 instructions after its store (ST_LD_GAP = 4); test_stack_gap.py tests the gap itself
GOOD = ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0), *PAD, vreload(2, "0x2", 0), STORE_OUT, "op706 #0x0"]


def test_the_positive_control_is_valid_and_runs(agx3c_bin):
    rc, msg = validate(agx3c_bin, GOOD)
    assert rc == 0 and "valid" in msg, msg
    m, out = interp(GOOD)
    assert out == [0x1234] * 32 and not m.violations


def test_a_slot_outside_the_frame_is_rejected_and_the_interpreter_faults(agx3c_bin):
    for lines in (["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x8", 0, 0), STORE_OUT, "op706 #0x0"],                     # store to word 4 of a 4-word frame
                  ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0), vreload(2, "0x20", 0), STORE_OUT, "op706 #0x0"]):   # reload of word 16
        rc, msg = validate(agx3c_bin, lines)
        assert rc == 1 and "outside the declared frame of 4 words" in msg, msg
        with pytest.raises(MemFault):
            interp(lines)


def test_reusing_a_live_slot_is_rejected_and_the_interpreter_computes_the_wrong_value(agx3c_bin):
    lines = ["frame 4", RLD, "op12715 R0, #0x0, #0x1111", "op12715 R3, #0x0, #0x2222", vstore("0x2", 0, 0), vstore("0x2", 3, 3), vreload(2, "0x2", 0), STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, lines)
    assert rc == 1 and "reused while its value was still live" in msg and "web v0" in msg, msg
    m, out = interp(lines)
    assert out == [0x2222] * 32 and out != [0x1111] * 32          # no fault: the interpreter shows the miscompilation, the validator is what refuses it


def test_words_4_to_7_while_u0_to_u3_are_live_are_rejected_and_flagged(agx3c_bin):
    lines = ["frame 8", RLD, "op12715 R0, #0x0, #0x1234", vstore("0xa", 0, 0), *PAD, vreload(2, "0xa", 0), STORE_OUT, "op706 #0x0"]      # word 5; the kernel reads u2 (the out buffer)
    rc, msg = validate(agx3c_bin, lines)
    assert rc == 1 and "words 4..7" in msg and "u0..u3" in msg, msg
    m, out = interp(lines)
    st = [v for v in m.violations if isinstance(v, StackViolation)]
    assert st and "words 4..7" in st[0].why and out == [0x1234] * 32          # the stack works; the state-block convention is what is violated
    rc, msg = validate(agx3c_bin, [l.replace("0xa", "0x10").replace("frame 8", "frame 12") for l in lines])
    assert rc == 0, msg                                                      # word 8 is fine


def test_a_reload_of_a_word_not_written_on_every_path_is_rejected(agx3c_bin):
    lines = ["frame 4", RLD, "succ 1", "succ 2", "block", "op12715 R0, #0x0, #0x7", vstore("0x2", 0, 0), *PAD, "succ 3", "block", "op574 R4, #0x0", "block", vreload(2, "0x2", 0),
             STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, lines)
    assert rc == 1 and "not written on every path" in msg, msg
    lines2 = [l if l != "block" or i != 8 else l for i, l in enumerate(lines)]
    # stored in both arms: valid
    both = ["frame 4", RLD, "succ 1", "succ 2", "block", "op12715 R0, #0x0, #0x7", vstore("0x2", 0, 0), *PAD, "succ 3", "block", "op12715 R0, #0x0, #0x9", vstore("0x2", 0, 0), *PAD, "block",
            vreload(2, "0x2", 0), STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, both, "neg_both.agx3s")
    assert rc == 0, msg


def test_a_reload_of_a_word_never_written_is_rejected_and_strict_flags_it(agx3c_bin):
    lines = ["frame 4", RLD, vreload(2, "0x2", 0), STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, lines)
    assert rc == 1 and "not written on every path" in msg, msg
    m, out = interp(lines)
    assert any("never wrote" in v.why for v in m.violations if isinstance(v, StackViolation))


def test_the_frame_size_must_match_the_highest_slot(agx3c_bin):
    for frame, ok in ((4, True), (8, False), (3, False)):
        rc, msg = validate(agx3c_bin, ["frame %d" % frame] + GOOD[1:])
        assert (rc == 0) == ok, (frame, msg)
        if not ok and frame == 8:
            assert "does not match the highest slot" in msg
    rc, msg = validate(agx3c_bin, GOOD[:1] + GOOD[1:2] + ["op12715 R0, #0x0, #0x1", vstore("0x6", 0, 0), *PAD, vreload(2, "0x6", 0), STORE_OUT, "op706 #0x0"])
    assert rc == 0, msg        # word 3: frame 4


def test_odd_slot_and_word_zero(agx3c_bin):
    for slot, text in (("0x3", "odd half index"), ("0x0", "stack word 0")):
        lines = ["frame 4", RLD, "op12715 R0, #0x0, #0x5", vstore(slot, 0, 0), vreload(2, slot, 0), STORE_OUT, "op706 #0x0"]
        rc, msg = validate(agx3c_bin, lines)
        assert rc == 1 and text in msg, msg
    with pytest.raises(Undefined):
        interp(["frame 4", RLD, "op12715 R0, #0x0, #0x5", vstore("0x3", 0, 0), STORE_OUT, "op706 #0x0"])
    m, out = interp(["frame 4", RLD, "op12715 R0, #0x0, #0x5", vstore("0x0", 0, 0), vreload(2, "0x0", 0), STORE_OUT, "op706 #0x0"])
    assert any("word 0" in v.why for v in m.violations if isinstance(v, StackViolation))


def test_a_spilled_value_must_not_be_read_from_its_register(agx3c_bin):
    lines = ["frame 4", RLD, "op12715 R0, #0x0, #0x1234", vstore("0x2", 0, 0), *PAD * 8, "op11082 R2, #0x0, R0, #0x0, R0, #0x0", STORE_OUT, "op706 #0x0"]
    rc, msg = validate(agx3c_bin, lines)
    assert rc == 1 and "read from a register although its stack slot is its live copy" in msg, msg


def test_a_stack_op_with_the_wrong_shape_is_refused_by_the_parser(agx3c_bin):
    rc, msg = validate(agx3c_bin, ["frame 4", RLD, "op615 #0x2, #0x0, #0x80700000, R0"])
    assert rc == 2 and "takes 5 operands" in msg


# ---------------------------------------------------------------------------------------------------------------- compile-time teeth
@pytest.mark.parametrize("hook,fragment", [("--test-bad-spill", "reused while its value was still live"), ("--test-bad-frame", "")])
def test_misallocated_stack_is_refused_at_compile_time(agx3c_bin, hook, fragment):
    r = run_bin(agx3c_bin, "compile", "k24", hook, "--out", SCRATCH)
    assert r.returncode == 1, r.stdout
    out = r.stdout + r.stderr
    assert "error" in out and (fragment in out or "stack word" in out or "frame" in out), out


def test_misallocated_stack_is_found_by_the_interpreter_when_the_validator_is_off(agx3c_bin):
    t, d, r = compile_k(agx3c_bin, "k24", "--test-bad-spill", "--test-skip-validate", seeds=3)
    assert t is not None
    with pytest.raises(AssertionError):
        check_kernel(t, d)                                              # slot reuse: words differ
    t, d, r = compile_k(agx3c_bin, "k24", "--test-bad-frame", "--test-skip-validate", seeds=3)
    with pytest.raises(MemFault):
        run_seed(textasm.load(t), d, d["seeds"][0])                      # frame 4 words too small: out-of-frame fault

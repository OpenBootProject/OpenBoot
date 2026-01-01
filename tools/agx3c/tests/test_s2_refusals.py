# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Refusals (task S2: use only control-flow sequences that occur in hardware-passed kernels; REFUSE the rest with "unsupported: ...").
Each refused shape names the open question of the open-questions list that blocks it (E4 break inside a nested if scope, E5 mid-body continue,
E6 nest-number rules / depth). The table below is the list that docs/BACKEND.md prints. Shapes that the design would emit but no kernel
shows are compiled with --unproven (flagged in the listing header) and run against Python references in the interpreter, so that the
day a hardware run answers the question the lowering is already checked; the default compile never emits them."""
import pytest

from test_s2_common import M, SENT, agx3c_bin, compile_extra, run_bin, run_words, write  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

# name -> (substring of the refusal, question id)
REFUSALS = {
    "u_loop_store_in_if": ("if with memory access in an arm inside a loop", "E6"),
    "u_nested_loop": ("loop nested in a loop", "E6"),
    "u_nested_loop_div": ("loop nested in a loop", "E6"),
    "u_break_in_if": ("break / continue / return inside an if", "E4"),
    "u_depth4": ("if nested deeper than 3", "E6"),
    "u_else_nest2": ("else arm at nest 2 with side effects", "E6"),
    "u_loop_in_if2": ("loop inside an if of nest >= 2", "E6"),
    "u_exit_phi": ("phi at the exit of a loop", "E4"),
}


def test_every_refusal_names_its_open_question(agx3c_bin):
    r = run_bin(agx3c_bin, "unsupported-cf")
    assert r.returncode == 0, r.stderr
    rows = {ln.split("|")[0].strip(): [f.strip() for f in ln.split("|")] for ln in r.stdout.splitlines()}
    assert set(rows) == set(REFUSALS)
    for name, (text, q) in REFUSALS.items():
        _n, expected, actual = rows[name]
        assert actual.startswith("unsupported: ") and text in actual and expected in actual, actual
        assert "the open-questions list" in actual and q in actual, actual
        print("%-20s refused: %s  [%s]" % (name, text, q))


@pytest.mark.parametrize("name", sorted(REFUSALS))
def test_refusal_is_a_clean_error_exit(agx3c_bin, name):
    r = run_bin(agx3c_bin, "extra-cf", name)
    assert r.returncode == 1
    assert "unsupported:" in r.stderr and "Assertion" not in r.stderr and "Segmentation" not in r.stderr


def test_k12_is_refused_for_the_nested_loop(agx3c_bin):
    r = run_bin(agx3c_bin, "compile", "k12")
    assert r.returncode == 1 and "loop nested in a loop" in r.stderr and "E6" in r.stderr


def test_continue_is_lowered_in_nir_and_never_reaches_the_back_end(agx3c_bin):
    """k11 has a `continue` (E5: encoding unknown): S0 lowers it to if / else, so the listing has no extra jump: one back edge, one
    break, nothing but op478 as a jump; the three ids op482 / op595 / op603 do not occur in any emitted listing"""
    r = run_bin(agx3c_bin, "compile", "k11", "--print")
    assert r.returncode == 0
    ids = [ln.split()[0] for ln in r.stdout.splitlines() if ln.startswith("op")]
    assert ids.count("op478") == 1 and ids.count("op599") == 1
    assert not {"op482", "op595", "op603", "op598"} & set(ids)


def test_validator_refuses_what_the_isel_refuses(agx3c_bin):
    """the same limits are enforced on a listing (a hand-made or a mutated one), not only inside the isel"""
    from test_s2_validators import nest_listing
    r = run_bin(agx3c_bin, "validate", write("nest4.s", "\n".join(nest_listing(4)) + "\n"))
    assert r.returncode == 1 and "E6" in r.stderr


# ---------------------------------------------------------------- the same shapes with --unproven: what the design would emit
def ref_depth4(a):
    out = [SENT] * 256
    for i in range(64):
        for q in range(4):
            if all(a[i] >> p & 1 for p in range(q + 1)):
                out[64 * q + i] = (a[i] + q) & M
    return out


def ref_else_nest2(a):
    out = [SENT] * 128
    for i in range(64):
        if a[i] & 1:
            if a[i] & 2:
                out[i] = (a[i] + 1) & M
            else:
                out[64 + i] = (a[i] + 2) & M
    return out


def ref_nested_loop(a):
    out = [SENT] * 64
    for i in range(64):
        out[i] = (2 * a[i]) & M            # sum over j < 2, k < 2 of a * k
    return out


def ref_nested_loop_div(a):
    out = [SENT] * 64
    for i in range(64):
        no, ni, s = a[i] & 3, (a[i] >> 2) & 3, 0
        for j in range(no):
            for k in range(ni):
                s += (j + 1) * (k + 1)
        out[i] = s & M
    return out


def ref_loop_store_in_if(a):
    out = [SENT] * 256
    for i in range(64):
        for j in range(4):
            if (a[i] >> j) & 1:
                out[i + 64 * j] = j
    return out


def ref_loop_in_if2(a):
    out = [SENT] * 64
    for i in range(64):
        if a[i] & 1 and a[i] & 2:
            out[i] = a[i] & 7
    return out


UNPROVEN = {"u_depth4": ref_depth4, "u_else_nest2": ref_else_nest2, "u_nested_loop": ref_nested_loop, "u_nested_loop_div": ref_nested_loop_div,
            "u_loop_store_in_if": ref_loop_store_in_if, "u_loop_in_if2": ref_loop_in_if2}


@pytest.mark.parametrize("name", sorted(UNPROVEN))
def test_unproven_variant_matches_the_reference_in_the_interpreter(agx3c_bin, name):
    import random
    text, r = compile_extra(agx3c_bin, name, "--unproven")
    assert r.returncode == 0, r.stderr
    assert "; UNPROVEN" in text
    prog = textasm.load(text)
    assert lastuse.lint(prog) == []
    ref = UNPROVEN[name]
    for seed in range(30):
        rng = random.Random(31000 + seed)
        a = [rng.getrandbits(32) if rng.random() < 0.5 else rng.choice([0, 1, 2, 3, 5, 7, 15]) for _ in range(72)]
        exp = ref(a)
        m, out = run_words(prog, a, nout=len(exp), strict=True)
        assert out[:len(exp)] == exp, (name, seed, [(i, out[i], exp[i]) for i in range(len(exp)) if out[i] != exp[i]][:3])
        assert not m.violations


@pytest.mark.parametrize("name", ["u_break_in_if", "u_exit_phi"])
def test_even_unproven_refuses_what_has_no_defined_lowering(agx3c_bin, name):
    """a break inside a nested if scope and a loop exit value need E4's answer to know what to emit: --unproven does not guess either"""
    r = run_bin(agx3c_bin, "extra-cf", name, "--unproven")
    assert r.returncode == 1 and "E4" in r.stderr

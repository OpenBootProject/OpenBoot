# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fix pass 1, finding C: what the STRICT interpreter (with the token model, `Machine.tokens`) catches of the review's broken listings, and where it cannot.

The token model checks the wait / token discipline on the instructions that execute: read of a pending result without its wait (b01), overwrite of a pending destination (b04), a second
pending producer of an rld token and bit 37 on a non-last load (b05), a wait on a token that nothing produced (b10; a wait on a token that was produced and is already retired is a redundant wait, not reported), something pending at a pop (b07). It does NOT model load latency (every load
completes at once, so a missing wait has no effect on the data), so it can never show a wrong VALUE caused by a missing wait; and it is a model of the compiler's discipline, off by default
(42 hardware-passed table kernels read results without a wait)."""
import re
from pathlib import Path

import pytest

from tools.agx3c.interp import ktab, ops, runner, textasm  # noqa: F401

BROKEN = Path(__file__).resolve().parent / "data" / "broken"


def run(name, frame=4, tokens=True):
    txt = re.sub(r"^frame \d+\n", "", (BROKEN / (name + ".agx3s")).read_text(), flags=re.M)
    prog = textasm.load(txt)
    cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), nbuf=2, nin=64, nout=64, frame=frame)
    k = ktab.Kernel(0, "x", 0, 0, b"", list(range(64)), [0] * 64, cfg)
    m = runner.setup(k, strict=True, prog=prog)
    m.tokens = tokens
    try:
        m.run()
    except Exception as e:      # noqa: BLE001
        return type(e).__name__, m
    return None, m


def kinds(m):
    return {type(v).__name__ for v in m.violations}


@pytest.mark.parametrize("name,needle", [
    ("b01_tuple_wait", "without waiting"), ("b04_waw_pending", "overwrites the destination"), ("b05_bit37_everywhere", "bit 37"),
    ("b07_pending_at_pop", "still pending"), ("b10_wait_on_pop", "nothing produced")])
def test_the_token_model_catches(name, needle):
    exc, m = run(name)
    assert any(needle in v.why for v in m.violations if type(v).__name__ == "TokenViolation"), (name, exc, m.violations[:3])
    exc, m = run(name, tokens=False)                       # without the model the interpreter says nothing about these (b07 / b10 / b05: no data effect)
    assert not any(type(v).__name__ == "TokenViolation" for v in m.violations)


@pytest.mark.parametrize("name", ["b02_tuple_drop", "b06_read_after_drop"])
def test_the_drop_model_catches(name):
    exc, m = run(name, tokens=False)
    assert "Violation" in kinds(m)


def test_b09_is_unsupported():
    exc, _m = run("b09_cc_unsupported")
    assert exc == "Unsupported"


@pytest.mark.parametrize("name", ["b03_skip_wrong_scope", "b08_index_overwritten_by_load", "hook_k23_test-bad-frame"])
def test_these_are_not_visible_to_the_interpreter(name):
    """b03: wrong words only when the jump is taken (input dependent: 32 of 64 lanes on the review's data, none on this one); b08 / k23: the interpreter completes loads at once (no latency model);
    the listing of k23 --test-bad-frame is k23 itself"""
    exc, m = run(name)
    # (b08 has a stack store and reload 2 instructions apart: the k25 gap report of Machine.stack_gap is not what this test is about)
    assert exc is None and not [v for v in m.violations if 'instruction(s) after the store of the same word' not in getattr(v, 'why', '')]


def test_every_compiler_kernel_keeps_the_token_discipline_on_the_interpreter():
    """the tokens flag is on in fuzz7.check_one: the kernels and every fuzz corpus (tests/test_s7_peep.py, test_fix1_fuzz.py) run under it"""
    from tools.agx3c import fuzz7
    import inspect
    assert "m.tokens = True" in inspect.getsource(fuzz7.check_one)

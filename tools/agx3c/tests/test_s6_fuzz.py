# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S6: the S4 fuzz corpus (fuzz, programs 0..299) and the S5 one (fuzz5, 0..299) re-run under --ra-limit=6 and --ra-limit=4.

Every program must compile or be refused cleanly ("out of registers ..." / "unsupported: ..."), and every program that compiled must match its reference (the NIR evaluator
on the lowered NIR) on all 8 input sets x all lanes, strict (last use, stack). The numbers (programs, spilled values, mismatches) are printed with -s and pinned as lower bounds.
The registers never exceed the limit; the stack frame of a compiled program is the one its highest slot needs."""
import json
import re

import pytest

from test_s6_common import SCRATCH, agx3c_bin, mismatch, run_bin  # noqa: F401
from tools.agx3c.interp import lastuse, textasm

N = 300
SEEDS = 8
_runs = {}


def fuzz(binary, cmd, limit, start=0, count=N):
    key = (cmd, limit, start, count)
    if key not in _runs:
        d = SCRATCH / "fuzz" / ("%s_l%d_%d_%d" % (cmd, limit, start, count))
        d.mkdir(parents=True, exist_ok=True)
        r = run_bin(binary, cmd, "--from", start, "--count", count, "--out", d, "--seeds", SEEDS, "--ra-limit=%d" % limit)
        _runs[key] = (d, r)
    return _runs[key]


def prefix(cmd):
    return "fz" if cmd == "fuzz" else "fz5_"


def names(d, cmd):
    return sorted(d.glob(prefix(cmd) + "*.json"))


@pytest.mark.parametrize("cmd", ["fuzz", "fuzz5"])
@pytest.mark.parametrize("limit", [6, 4])
def test_fuzz_corpus_under_a_tiny_register_file(agx3c_bin, cmd, limit):
    d, r = fuzz(agx3c_bin, cmd, limit)
    lines = [ln for ln in r.stdout.splitlines() if ln.strip()]
    assert len(lines) == N, (len(lines), r.stderr[:300])
    refused = [ln for ln in lines if ": ok," not in ln]
    for ln in refused:                                          # a refusal is a clean one-line message, never a crash
        assert re.search(r"error: (out of registers|unsupported)", ln), ln
    jsons = names(d, cmd)
    assert len(jsons) == N - len(refused)
    bad, spilled, spills, loops, maxr, frames = [], 0, 0, 0, 0, 0
    for jp in jsons:
        dd = json.loads(jp.read_text())
        text = jp.with_suffix(".agx3s").read_text()
        prog = textasm.load(text)
        assert lastuse.lint(prog) == [], jp.name
        maxr = max(maxr, dd["info"]["num_gprs"])
        info = dd.get("s6", {})
        if info.get("spilled_values"):
            spilled += 1
            spills += info["spilled_values"]
            frames = max(frames, info["frame_words"])
            assert dd["cfg"]["frame"] == info["frame_words"]
        loops += "op478" in text
        for sd in dd["seeds"]:
            m = mismatch(prog, dd, sd)
            if m:
                bad.append((jp.name, sd["seed"], m))
                break
    print("\n%s --ra-limit=%d: %d programs, %d compiled, %d refused cleanly, %d with spills (%d spilled values in all, largest frame %d words), %d with a loop, "
          "max registers %d, %d mismatches" % (cmd, limit, N, len(jsons), len(refused), spilled, spills, frames, loops, maxr, len(bad)))
    assert bad == [], bad[:5]
    assert maxr <= limit
    assert len(jsons) >= N // 2 and spilled >= 100     # the limit really forces spills in most programs

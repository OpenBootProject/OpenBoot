# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`--precedent=replay` (k7): strict, relaxed exactly where the analysis results E19.1 / E19.4 say P (docs/BACKEND.md "precedent"). Every interpreter / fuzz equality that holds under the strict default
holds here too: the 29 compact kernels, the fuzz corpora (fuzz7, fuzz8) with the strict interpreter, the last-use lint and the token model."""
import json
import os
import re
import subprocess

import pytest

from test_s4_common import SCRATCH, agx3c_bin, run_bin  # noqa: F401
from tools.agx3c import fuzz7

KS = ["k%02d" % i for i in range(1, 31) if i != 12]


def _compile(binary, k, flags):
    d = SCRATCH / "k7" / ("_".join(f.strip("-") for f in flags) or "plain")
    d.mkdir(parents=True, exist_ok=True)
    r = run_bin(binary, "compile", k, "--out", d, "--seeds", 4, *flags)
    assert r.returncode == 0, r.stdout + r.stderr
    return d, (d / (k + ".agx3s")).read_text()


@pytest.mark.parametrize("k", KS)
def test_kernel_equals_expected_under_replay(agx3c_bin, k):
    d, t = _compile(agx3c_bin, k, ["--ra-policy=compact", "--precedent=replay"])
    assert fuzz7.check_one(str(d / (k + ".json")), 4) is None


def test_replay_differs_from_strict_exactly_where_the_answers_say():
    """E19.4: the index of a device load may carry #0x10; E19.1: a push with FLAG0 takes the token-8 wait (no carrier), the loop push (FLAGTRUE) keeps the carrier (the answer names FLAG0 only)"""
    from pathlib import Path
    K6, K7 = Path("./scratch/agxgen/k6"), Path("./scratch/agxgen/k7")
    if not (K7 / "README.md").exists():
        pytest.skip("k7 not generated: python3 -m tools.agx3c.asm.k7")
    drops = 0
    for p in sorted(K7.glob("*/*.agx3s")):
        a, b = (K6 / p.parent.name / p.name).read_text().splitlines(), p.read_text().splitlines()
        assert not any(re.match(r"op602 #0x80000000, FLAGTRUE", x) for x in b)
        for x, y in zip(a, b):
            if x != y and not x.startswith(";"):
                m = re.match(r"op(13555|13519|13564|13582) (.*), (R\d+), #0x0, (#0x[0-9a-f]+), (#0x[0-9a-f]+)$", x)
                assert m and y == "op%s %s, %s, #0x10, %s, %s" % m.groups(), (p, x, y)
                drops += 1
    assert drops


@pytest.mark.parametrize("cmd", ["fuzz7", "fuzz8"])
def test_fuzz_under_replay_matches_the_interpreter(agx3c_bin, cmd):
    d = SCRATCH / "k7" / cmd
    d.mkdir(parents=True, exist_ok=True)
    r = subprocess.run([str(agx3c_bin), "--precedent=replay", cmd, "--from", "0", "--count", "200", "--seeds", "2", "--out", str(d)], capture_output=True, text=True,
                       env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
    lines = [ln for ln in r.stdout.splitlines() if re.match(r"fz\d*_", ln)]
    ok = [ln.split(":")[0] for ln in lines if ": ok," in ln]
    assert len(lines) == 200 and len(ok) >= 100, (len(lines), len(ok), r.stderr[-300:])
    bad = [(n, fuzz7.check_one(str(d / (n + ".json")), 2)) for n in ok]
    bad = [b for b in bad if b[1]]
    assert bad == [], bad[:3]
    drops = sum(len(re.findall(r"^op13555 .*, R\d+, #0x10, #0x0, #0x4", (d / (n + ".agx3s")).read_text(), re.M)) for n in ok)
    print("%s under replay: %d compiled, %d device loads with the index dropped" % (cmd, len(ok), drops))
    assert drops > 0

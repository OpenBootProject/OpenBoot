# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 item 1: asm/verify passes cfg.frame / rawmask / raw / init to the interpreter (text_equals_expected for k23..k30), the handed-over k4 bytes stay identical, gen_docs knows the S6 rows."""
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

from tools.agx3c.asm import blackbox as B

OUT = Path(os.environ.get('OUT', './scratch/agx3c-build/agx3c'))
K4 = Path('./scratch/agxgen/k4/compact')
SCRATCH = Path('./scratch/agx3c-scratch-s7/hk4')
ok, why = B.available()
need = [pytest.mark.skipif(not ok, reason=why or ''), pytest.mark.skipif(not (OUT / 'agx3c').exists(), reason='compiler binary absent')]


@pytest.mark.parametrize('kernel', ['k23', 'k24', 'k25', 'k26', 'k27', 'k28', 'k29', 'k30'])
@pytest.mark.parametrize('_m', need)
def test_text_equals_expected_and_k4_bytes_identical(kernel, _m):
    from tools.agx3c.asm import pipeline as P
    s = P.run(kernel, 'compact', str(SCRATCH), quiet=True)                      # the default (strict precedent)
    assert s['text_equals_expected'] == s['dis_equals_text'] == s['seeds'] == 4
    if (K4 / (kernel + '.bin')).exists():
        # k4 was made before fix pass 1: compare with the old behaviour
        s = P.run(kernel, 'compact', str(SCRATCH / 'off'), quiet=True, flags=['--precedent=off'])
        assert s['text_equals_expected'] == s['dis_equals_text'] == s['seeds'] == 4
        SC = SCRATCH / 'off'
        if kernel in ('k25', 'k26'):
            # k25 FAILED on hardware (store and reload of one stack word 1 instruction apart; k26: 3). The compiler no longer emits such pairs (ST_LD_GAP = 4), so these two differ from the old
            # hand-over files BY DESIGN (the old files are kept: their bytes ran on hardware). The fresh run above already proved text == expected == dis on 4 seeds.
            from tools.agx3c.interp import stackgap
            assert stackgap.min_distance((K4 / (kernel + '.agx3s')).read_text()) <= 4 < (stackgap.min_distance((SC / (kernel + '.agx3s')).read_text()) or 99)
            return
        # the hand-over files are not rewritten: listing, bytes and the sha in its bytes.json equal the fresh run
        assert (SC / (kernel + '.agx3s')).read_bytes() == (K4 / (kernel + '.agx3s')).read_bytes()
        assert (SC / (kernel + '.bin')).read_bytes() == (K4 / (kernel + '.bin')).read_bytes()
        old = json.loads((K4 / (kernel + '.bytes.json')).read_text())
        assert old['bytes_sha256'] == hashlib.sha256((SC / (kernel + '.bin')).read_bytes()).hexdigest()


def test_gen_docs_runs_and_has_the_s6_rows(tmp_path):
    here = Path(__file__).resolve().parents[1]
    r = subprocess.run([sys.executable, str(here / 'gen_docs.py')], capture_output=True, text=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1'))
    assert r.returncode == 0, r.stderr
    t = (here / 'docs' / 'SUBSET.md').read_text()
    for op in (615, 14982, 606):
        assert any(ln.startswith('| %d |' % op) for ln in t.splitlines()), op
    assert 'NOT IMPLEMENTED (decoded only): operand meaning not documented' not in ''.join(ln for ln in t.splitlines() if ln.startswith('| 615 |') or ln.startswith('| 14982 |'))

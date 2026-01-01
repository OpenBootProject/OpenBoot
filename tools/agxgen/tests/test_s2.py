# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s2 vertex spike (offline only): control = gen_rtri byte for byte, own = captured r_tri vertex program + 2 black-box fmul, the four U-destination copies verbatim from the
capture (E21.1; decision D2 of the s2 design); pixel self-verdicts PASS, cross verdicts FAIL; refuses to write into ./scratch/agxgen."""
import os
import sys

import pytest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')))
from tools.agx3c.asm import blackbox as BB  # noqa: E402

ok, why = BB.available()
pytestmark = pytest.mark.skipif(not ok, reason=why)


def test_vs_spike_offline(tmp_path):
    from tools.agxgen import s2
    log = s2.vs_spike(str(tmp_path))
    text = '\n'.join(log)
    assert 'ctl .rpl == plain gen_rtri build: True' in text
    assert "own instruction sources: {'black box': 10, 'captured instruction (verbatim)': 4}" in text
    assert "'s2_vs_spike_ctl': ('PASS'" in text and "'s2_vs_spike_own': ('PASS'" in text
    assert text.count("('FAIL'") == 2
    rows = [l.split('\t') for l in open(os.path.join(str(tmp_path), 'provenance.tsv')).read().splitlines()[1:]]
    cap = [r for r in rows if r[0] == s2.SPIKE_OWN and r[3] == s2.SRC_CAP]
    assert len(cap) == 4 and all(r[2].startswith('op612 U') for r in cap)


def test_vs_spike_refuses_hardware_directory():
    from tools.agxgen import s2
    with pytest.raises(SystemExit):
        s2.main(['vs-spike', '--scratch', './scratch/agxgen/s2'])

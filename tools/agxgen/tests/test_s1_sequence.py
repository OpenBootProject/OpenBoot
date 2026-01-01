# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""s1 / s2 hardware command sequence (HANDOVER-FOR-HW.md RESULTS s1, 2026-11-22): render 11 <id>; render 17 <id>; render 9 1; render 6; render 12."""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..')))
from tools.agxgen import s1  # noqa: E402


def test_sequence_is_the_hardware_sessions():
    assert s1.run_sequence() == 'agxfw render 11 <id>; render 17 <id>; render 9 1; render 6; render 12'
    assert s1.run_sequence(355) == 'agxfw render 11 355; render 17 355; render 9 1; render 6; render 12'


def test_sequence_markdown_lists_every_set_in_order(tmp_path):
    p = tmp_path / 'rows.txt'
    p.write_text('354\ta_ctl\tS1("a_ctl")\ts1\n355\ta_own\tS1("a_own")\ts1\n356\tb_ctl\tS1("b_ctl")\ts1\n357\tb_own\tS1("b_own")\ts1\n')
    rows = s1.read_rows(str(p))
    assert rows == [(354, 'a_ctl'), (355, 'a_own'), (356, 'b_ctl'), (357, 'b_own')]
    txt = s1.sequence_markdown(rows, 't')
    lines = [l for l in txt.splitlines() if 'render 11 3' in l]
    assert [l.split('#')[1].strip() for l in lines] == ['a_ctl', 'a_own', 'b_ctl', 'b_own']
    assert all('render 17 %d' % i in l for i, l in zip((354, 355, 356, 357), lines))
    assert all('render 9 1; render 6; render 12' in l for l in lines)


def test_pinned_handover_is_refused(tmp_path):
    import pytest
    with pytest.raises(SystemExit):
        s1.main(['sequence', '--rows', os.devnull, '--out', str(tmp_path / 'handover.md')])

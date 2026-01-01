# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""every committed generated file (the three XML files of this tool) is up to date; --all regenerates them"""
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
import genpack  # noqa: E402


@pytest.mark.parametrize('xml', genpack.ALL_XML)
def test_committed_generated_files_up_to_date(xml):
    m, py, c = genpack.build(os.path.join(AGXGEN, xml))
    mn = genpack.module_name(xml)
    with open(os.path.join(AGXGEN, 'gen', mn + '.py')) as f:
        assert f.read() == py, 'gen/%s.py stale: rerun python3 tools/agxgen/genpack.py --all' % mn
    with open(os.path.join(AGXGEN, 'gen', mn + '.h')) as f:
        assert f.read() == c, 'gen/%s.h stale: rerun python3 tools/agxgen/genpack.py --all' % mn


def test_module_names():
    assert [genpack.module_name(x) for x in genpack.ALL_XML] == ['agx3_pack', 'agx3_user_pack', 'agx3_desc_pack']
    assert genpack.module_name('/x/agx3_foo.xml') == 'agx3_foo_pack'


def test_all_flag_rejects_other_arguments(capsys):
    with pytest.raises(SystemExit):
        genpack.main(['--all', '--check'])

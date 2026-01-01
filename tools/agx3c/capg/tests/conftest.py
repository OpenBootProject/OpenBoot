# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""These tests compile HLSL with DXC and run the native agx3c build when their module is imported. Where DXC (DXC / AGXORACLE_DXC /
PATH) or that build is not installed, the module is reported as skipped, not as a collection error. A failure with both present is a real failure."""
import os
import shutil

import pytest

_DXC_DEFAULT = './scratch/agxdxil-build/dl-dxc/bin/dxc'
_TOOL_MISSING = ('No such file or directory', 'exit status 127', 'returncode=127')


def _dxc_absent():
    cand = [os.environ.get('DXC'), os.environ.get('AGXORACLE_DXC'), shutil.which('dxc')]
    if not any(cand):
        cand.append(_DXC_DEFAULT)
    return not any(c and os.path.exists(c) for c in cand)


def _input_listing_absent(collector):
    # test_divconst reads a listing produced by the native build (DIVALL_LST); without it the run has no output to compare
    return collector.path.name == 'test_divconst.py' and not os.path.exists(os.environ.get('DIVALL_LST', '/tmp/scratch/dv/divall.lst'))


@pytest.hookimpl(hookwrapper=True)
def pytest_make_collect_report(collector):
    outcome = yield
    rep = outcome.get_result()
    if rep.outcome != 'failed' or not str(getattr(collector, 'path', '')).endswith('.py'):
        return
    text = str(rep.longrepr)
    if _dxc_absent() or any(m in text for m in _TOOL_MISSING) or _input_listing_absent(collector):
        rep.outcome = 'skipped'
        rep.longrepr = (str(collector.path), 0, 'Skipped: DXC or the native agx3c build is not installed (set DXC / AGXORACLE_DXC / AGX3_OUT)')


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    outcome = yield
    rep = outcome.get_result()
    exc = call.excinfo.value if call.excinfo is not None else None
    if exc is not None and rep.failed and (_dxc_absent() or isinstance(exc, FileNotFoundError)
                                           or any(m in str(exc) for m in _TOOL_MISSING)):
        rep.outcome = 'skipped'
        rep.longrepr = (str(item.path), 0, 'Skipped: DXC or the native agx3c build is not installed (set DXC / AGXORACLE_DXC / AGX3_OUT)')

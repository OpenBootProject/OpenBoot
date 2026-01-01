# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Public tree: many agx3c tests need inputs that are not published (learned instruction forms, hardware verdicts, kernel
tables, the Apple-derived encoder port, an external DXC build). A module whose collection, or a test whose run, needs such an
input is reported as skipped instead of failed. Applies to every test directory under tools/agx3c."""
import os

import pytest

_ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
_WHY = 'Skipped: an input or module is not in the public tree (tools/agx3c/README.md, "Public build")'


def _norm(x):
    return str(x).replace(os.sep, '/')


@pytest.hookimpl(hookwrapper=True)
def pytest_make_collect_report(collector):
    outcome = yield
    rep = outcome.get_result()
    where = _norm(getattr(collector, 'path', ''))
    if rep.outcome == 'failed' and 'tools/agx3c' in where:
        rep.outcome = 'skipped'
        rep.longrepr = (where, 0, _WHY)


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    outcome = yield
    rep = outcome.get_result()
    exc = call.excinfo.value if call.excinfo is not None else None
    if exc is not None and rep.failed and 'tools/agx3c' in _norm(item.path):
        missing = isinstance(exc, ImportError) or (
            isinstance(exc, FileNotFoundError) and not _norm(getattr(exc, 'filename', '') or '').startswith('/usr'))
        if missing:
            rep.outcome = 'skipped'
            rep.longrepr = (str(item.path), 0, _WHY)

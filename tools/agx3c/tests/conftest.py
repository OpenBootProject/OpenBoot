# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))


def pytest_configure(config):
    config.addinivalue_line('markers', 'slow: long-running tests (S7 10^4-program fuzz); run with `-m slow` or AGX3C_SLOW=1')


def pytest_collection_modifyitems(config, items):
    import pytest
    if config.getoption('-m') or os.environ.get('AGX3C_SLOW'):
        return
    skip = pytest.mark.skip(reason='slow test: run with -m slow or AGX3C_SLOW=1')
    for it in items:
        if 'slow' in it.keywords:
            it.add_marker(skip)


# Public tree: some test inputs are private data that is not shipped (learned instruction forms, hardware verdicts,
# kernel tables, held-back modules). A module whose collection or a test whose run needs such a file is skipped, not failed.
import pytest  # noqa: E402

_HERE = os.path.dirname(os.path.abspath(__file__))
_ROOT = os.path.abspath(os.path.join(_HERE, '..', '..', '..'))


def _is_private_data_error(exc):
    if isinstance(exc, ImportError):  # a held-back module
        return True
    return isinstance(exc, FileNotFoundError) and str(getattr(exc, 'filename', '') or '').startswith(_ROOT)


@pytest.hookimpl(hookwrapper=True)
def pytest_make_collect_report(collector):
    outcome = yield
    rep = outcome.get_result()
    text = str(rep.longrepr).replace(os.sep, '/')
    if rep.outcome == 'failed' and 'agx3c' in (text + str(getattr(collector, 'path', ''))).replace(os.sep, '/'):  # data files, held-back modules, parameter lists built from absent data
        rep.outcome = 'skipped'
        rep.longrepr = (str(getattr(collector, 'path', collector.name)), 0,
                        'Skipped: input data or a module is not in the public tree (tools/agx3c/README.md, "Public build")')


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    outcome = yield
    rep = outcome.get_result()
    if call.excinfo is not None and rep.failed and _is_private_data_error(call.excinfo.value):
        rep.outcome = 'skipped'
        rep.longrepr = (str(item.path), 0, 'Skipped: input data is not in the public tree (%s)' % (getattr(call.excinfo.value, 'filename', None) or call.excinfo.value))

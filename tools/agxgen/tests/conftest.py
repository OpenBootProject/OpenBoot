# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))      # tools/agxgen: the modules (and the generated gen/ package) import flat in every test
sys.path.insert(0, HERE)                       # tests/: corpus.py
import corpus
import scenecache


def pytest_addoption(parser):
    parser.addoption('--all-corpora', action='store_true', default=False,
                     help='run the corpus tests over corpora 1 and 2 as well (default: corpus 3 only); same as AGXGEN_ALL_CORPORA=1 / AGXGEN_CORPORA=1,2,3')


def pytest_configure(config):
    if config.getoption('--all-corpora'):
        scenecache.select('1,2,3')


def pytest_sessionfinish(session, exitstatus):
    scenecache.close_all()

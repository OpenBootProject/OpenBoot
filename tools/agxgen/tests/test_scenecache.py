# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""scenecache.py: the one corpus selector and scene cache; the three switches map onto the same selection."""
import os
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
import scenecache as SC  # noqa: E402


@pytest.fixture(autouse=True)
def clean_env(monkeypatch):
    monkeypatch.delenv('AGXGEN_CORPORA', raising=False)
    monkeypatch.delenv('AGXGEN_ALL_CORPORA', raising=False)
    saved = SC._override
    SC._override = None
    yield
    SC._override = saved


def test_default_is_corpus_3():
    assert SC.selection() == ['3'] and not SC.explicit()
    assert SC.selection(default=SC.ALL_IDS) == ['1', '2', '3']


def test_the_switches_and_their_precedence(monkeypatch):
    monkeypatch.setenv('AGXGEN_ALL_CORPORA', '1')
    assert SC.selection() == ['1', '2', '3'] and SC.explicit()
    monkeypatch.setenv('AGXGEN_CORPORA', '3, 1')
    assert SC.selection() == ['3', '1']                     # AGXGEN_CORPORA beats AGXGEN_ALL_CORPORA, order kept
    SC.select('2')
    assert SC.selection() == ['2']                          # an in-process select() (pytest --all-corpora) beats both
    SC.select(None)
    assert SC.selection() == ['3', '1']
    monkeypatch.setenv('AGXGEN_CORPORA', '7,x,2')
    assert SC.selection() == ['2']                          # unknown ids are ignored


def test_scene_dirs_follow_the_selection(monkeypatch, tmp_path):
    for c in '123':
        for n in ('r_a', 'r2_b', 'x_not_a_scene'):
            (tmp_path / c / n).mkdir(parents=True)
        (tmp_path / c / 'r_file').write_text('')
    monkeypatch.setattr(SC, 'ROOTS', {c: str(tmp_path / c) for c in '123'})
    assert [(c, os.path.basename(d)) for c, d in SC.scene_dirs()] == [('3', 'r2_b'), ('3', 'r_a')]
    SC.select('1,3')
    assert [c for c, _ in SC.scene_dirs()] == ['1', '1', '3', '3']
    assert [c for c, _ in SC.scene_dirs(['2'])] == ['2', '2']
    assert SC.have_data() is True


class FakeScene(object):
    made = []

    def __init__(self, path):
        if path.endswith('boom'):
            raise OSError('cannot load')
        self.path, self.closed = path, False
        self.records = [] if path.endswith('norec') else [1]
        FakeScene.made.append(path)

    def close(self):
        self.closed = True


def test_cache_loads_once_and_closes(monkeypatch):
    monkeypatch.setattr(SC.capture, 'Scene', FakeScene)
    FakeScene.made = []
    a = SC.load('/x/ok')
    assert SC.load('/x/ok') is a and SC.get('/x/ok') is a
    assert FakeScene.made == ['/x/ok']
    norec = SC.load('/x/norec')                              # a capture without a render record still loads (tests assert on it) ...
    assert norec.records == [] and SC.get('/x/norec') is None   # ... but get() says None
    assert SC.get('/x/boom') is None
    with pytest.raises(OSError):
        SC.load('/x/boom')
    assert FakeScene.made == ['/x/ok', '/x/norec']          # the failure is cached too
    SC.close_all()
    assert a.closed and norec.closed and not SC._CACHE


def collected(args, env=None):
    e = dict(os.environ, **(env or {}))
    for k in ('AGXGEN_CORPORA', 'AGXGEN_ALL_CORPORA'):
        if not env or k not in env:
            e.pop(k, None)
    r = subprocess.run([sys.executable, '-m', 'pytest', os.path.join(HERE, 'test_capture.py'), '--collect-only', '-q', '-p', 'no:cacheprovider'] + args,
                       env=e, capture_output=True, text=True, cwd=AGXGEN)
    return {l.split('[')[1].split('-')[0] for l in r.stdout.splitlines() if 'test_corpus_loads[' in l}


@pytest.mark.skipif(not SC.have_data(every=True), reason='corpora absent')
def test_pytest_switches_select_the_same_corpora():
    assert collected([]) == {'c3'}
    assert collected(['--all-corpora']) == {'c1', 'c2', 'c3'}
    assert collected([], {'AGXGEN_ALL_CORPORA': '1'}) == {'c1', 'c2', 'c3'}
    assert collected([], {'AGXGEN_CORPORA': '2,3'}) == {'c2', 'c3'}

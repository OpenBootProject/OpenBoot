# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""pytest layer over scenecache.py (the one corpus selector and scene cache of agxgen).

The default run uses corpus 3 only (it re-captures corpora 1 and 2).  `pytest --all-corpora` or AGXGEN_ALL_CORPORA=1 selects corpora 1, 2 and 3,
AGXGEN_CORPORA=1,2,3 picks any list; the selection holds for every test, whether it parametrises over scenes (corpus_scenes) or iterates
scenecache.iter_scenes().  See scenecache.py.
"""
import os, sys
import pytest
import scenecache

ALL_CORPORA = [(c, scenecache.ROOTS[c]) for c in scenecache.ALL_IDS]
CANNOT_LOAD = scenecache.CANNOT_LOAD
R2_T0 = os.path.join(scenecache.ROOTS['2'], 'r2_t0')

load_scene = scenecache.load          # the session cache is scenecache's; closed at session end by conftest
close_all = scenecache.close_all
active_corpora = scenecache.corpora

have_data = scenecache.have_data(every=True)
needs_data = pytest.mark.skipif(not have_data, reason='./scratch/src capture corpora absent')


def corpus_scenes():
    out = []
    for cid, d in scenecache.scene_dirs():
        nm = os.path.basename(d)
        marks = []
        if (cid, nm) in CANNOT_LOAD:
            marks.append(pytest.mark.xfail(reason=CANNOT_LOAD[(cid, nm)], strict=True, raises=AssertionError))
        out.append(pytest.param(d, id='c%s-%s' % (cid, nm), marks=marks))
    return out


def scene3(name):
    """loaded scene `name` of corpus 3, or pytest.skip when the corpus or the scene is absent"""
    d = os.path.join(scenecache.ROOTS['3'], name)
    if not os.path.isdir(d):
        pytest.skip('corpus 3 scene %s absent' % name)
    return scenecache.load(d)

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Hand-over drift: every CURRENT set of ./scratch/agxgen/all/index.tsv is rebuilt with today's code and compared, file by file, with the file on disk (drift.py).

A set the hardware run runs must be what the code builds.  m5b found eight m4 sets that were written before two deliberate rule corrections and never rewritten; this test makes the next
silent drift fail.  When a rule changes on purpose, the affected sets are rebuilt as new `_rN` files (see m5a / m5b) and the old ones leave the index.
"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import blobstore, drift as D   # noqa: E402

INDEX = D.INDEX
ROWS = D.read_index(INDEX) if os.path.exists(INDEX) else []

# held sets (index status "hold", ids 317..319; do not run): the files on disk were written with the old pool VA rule and were never replaced (m3f skips GEO).  Known drift, listed so that it is visible;
# strict xfail: the day somebody rebuilds them, the test says so
KNOWN_DRIFT = {'gen_geo10k': 'held set, old pool VA rule (m5b-report.md)', 'gen_geo100k': 'held set, old pool VA rule (m5b-report.md)', 'gen_geo1m': 'held set, old pool VA rule (m5b-report.md)'}


@pytest.fixture(scope='module')
def ctx():
    return blobstore.Store().load(), D._counterpart_table()


def test_the_index_is_there_and_names_every_unrebuildable_set():
    assert len(ROWS) >= 181
    names = {r['name'] for r in ROWS}
    assert set(D.UNREBUILDABLE) <= names
    # the only sets this tool cannot rebuild: the m2 controls / variants (no driver in the tree); everything else has a rebuild path
    assert {r['name'] for r in ROWS if r['directory'] == 'm2'} >= set(D.UNREBUILDABLE)


def test_unrebuildable_sets_are_exactly_the_listed_m2_sets(ctx):
    store, ct = ctx
    got = {}
    for r in ROWS:
        if r['directory'] == 'm2' or r['name'] in D.UNREBUILDABLE:
            try:
                import tempfile
                with tempfile.TemporaryDirectory() as tmp:
                    D.rebuild_files(r, tmp, store, ct)
            except D.Unrebuildable as e:
                got[r['name']] = str(e)
    assert set(got) == set(D.UNREBUILDABLE) | {'gen_t0'}


@pytest.mark.parametrize('row', [pytest.param(r, id=r['name'], marks=([pytest.mark.xfail(strict=True, reason=KNOWN_DRIFT[r['name']])] if r['name'] in KNOWN_DRIFT else [])) for r in ROWS])
def test_current_set_rebuilds_to_the_file_on_disk(row, ctx):
    store, ct = ctx
    status, detail = D.compare(row, D.ROOT, store, ct)
    if status == 'unrebuildable':
        assert row['name'] in D.UNREBUILDABLE or row['name'] == 'gen_t0', 'no rebuild path: %s' % detail
        pytest.skip('not rebuildable (listed): %s' % detail)
    assert status == 'same', '%s drifted from the code: %s' % (row['name'], detail)


# ---------------------------------------------------------------- the s1 / s2 batches (compiler-made code): rebuilt with today's code and compared with ./scratch/agxgen/s1 and /s2
@pytest.fixture(scope='module', params=['s1', 's2'])
def batch(request, tmp_path_factory):
    b = request.param
    if not D.batch_names(b):
        pytest.skip('batch %s is not written under %s' % (b, D.ROOT))
    code_dir = D.BATCH_CODE_DIRS[b]
    if not os.path.isdir(code_dir):
        pytest.skip('compiler delivery directory %s missing' % code_dir)
    scratch = str(tmp_path_factory.mktemp('batch_' + b))
    D.batch_rebuild(b, scratch)
    return b, scratch


def test_batch_sets_rebuild_to_the_files_on_disk(batch):
    b, scratch = batch
    res = D.batch_compare(b, scratch)
    assert res, 'no sets in the batch'
    bad = [(n, d) for n, st, d in res if st != 'same']
    assert not bad, '%s sets drifted from the code: %s' % (b, bad)

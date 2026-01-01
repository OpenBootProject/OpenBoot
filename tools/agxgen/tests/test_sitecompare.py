# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Relocation sites of the hardware-proven containers against agxgen's sites (task E, second half): the comparison runs over every set of replay12 / 13 / 14 whose scene is in
corpus 3 and its mismatches are written to inventory/container-sites.tsv.  Mismatches are LISTED, not asserted away: this test only pins the volume of the comparison."""
import os

import pytest

import sitecompare as SC
from corpus import needs_data
from passes import all_passes


def test_first_line_names_the_source_scene(tmp_path):
    assert SC.FIRST.match('replay container of ./scratch/x/scenes/r_tri (macOS 27.3 capture)').group(1) == './scratch/x/scenes/r_tri'
    assert SC.FIRST.match('set b3_wire from ./scratch/y/scenes3/r_wire (tools/agxtri/mkset14.py), dumps').group(1) == './scratch/y/scenes3/r_wire'
    assert not SC.FIRST.match('r_bl_add | no container byte outside the targets changes')


@needs_data
@pytest.mark.skipif(not all(os.path.isdir(d) for d in SC.REPLAY_DIRS), reason='replay directories absent')
def test_container_sites_against_agxgen_sites():
    passes = {n: p for n, s, r, p in all_passes() if r.index == 0}
    rows, stats = SC.compare(passes)
    assert len(stats) >= 100
    matched = sum(v[0] for v in stats.values())
    assert matched > 5000, matched
    kinds = {r[2] for r in rows}
    assert kinds <= {'container_only', 'agxgen_only', 'target_differs'}
    out = os.environ.get('AGXGEN_CONTAINER_TSV', SC.DEFAULT_TSV)
    if os.path.isdir(os.path.dirname(out)):
        SC.write_tsv(rows, out)
        assert os.path.getsize(out) > 0

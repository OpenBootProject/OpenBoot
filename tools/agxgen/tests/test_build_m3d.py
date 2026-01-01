# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3d: leftovers flipped to GENERATED (depth output, several vertex buffers with a nil slot, viewport / scissor arrays, lossy target, 4x MSAA depth), refusals that stay, and the stale-pool finding of the
prefill scenes.  A scene listed here is GENERATED with zero overrides."""
import pytest

import blobstore
import rules
import scoreboard as SB
from corpus import needs_data

_S = {}


def store():
    if 'st' not in _S:
        _S['st'] = blobstore.Store().load()
    return _S['st']


def ev(name):
    return SB.evaluate(name, store(), indep=False)


M3D_GENERATED = ['r_depth_out', 'r3_vbuf_multi', 'r3_scis_array', 'r3_fbc_lossy', 'r3_ms4_depth', 'r_ms4_depth', 'r_clear_ms4', 'r2_clrsz_ms4_1920x1080', 'r2_f_layered']


@needs_data
@pytest.mark.parametrize('name', M3D_GENERATED)
def test_m3d_scene_is_generated_with_zero_overrides(name):
    r = ev(name)
    assert r['status'] == 'GENERATED', (r['status'], r['reasons'], list(r['groups'].items())[:6], r['features'])
    assert r['n'] == 0

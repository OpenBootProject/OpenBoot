# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Validation of the reference rasteriser against the real GPU output of the corpus-3 scenes (the capture program's read-back files rt-*.bin).

The contract: for every scene the rasteriser supports, EVERY exact-class pixel equals the GPU's; approx-class pixels (filtered textures, sloped depth, float32 interpolation,
sRGB encoder, compressed-texture decode) differ by at most 2 codes (or 1e-5 for float values); edge-class pixels are only counted.  Skipped when ./scratch/src is absent.
"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen.refrast import corpus                                     # noqa: E402

pytestmark = pytest.mark.skipif(not os.path.isdir(corpus.CAPTURE_ROOT), reason='capture corpus 3 not available')
NAMES = corpus.scene_names() if os.path.isdir(corpus.CAPTURE_ROOT) else []
_RES = {}


def result(name):
    if name not in _RES:
        _RES[name] = corpus.compare_scene(name)
    return _RES[name]


def test_corpus_has_271_scenes():
    assert len(NAMES) == 271


@pytest.mark.parametrize('name', NAMES)
def test_exact_class_pixels_equal(name):
    r = result(name)
    assert r['status'] in ('OK', 'UNSUPPORTED', 'NOT_COMPARABLE'), (name, r['status'], r.get('missing'))
    for iname, res in r['images'].items():
        e = res['stats']['exact']
        assert e[0] == e[1], '%s %s: %d of %d exact-class pixels differ (max error %g)' % (name, iname, e[1] - e[0], e[1], res['maxerr']['exact'])
        assert res['maxerr']['approx'] <= 2, '%s %s: approx-class error %g' % (name, iname, res['maxerr']['approx'])


def test_validation_summary():
    st = {}
    ex = ed = [0, 0]
    ex, ed = [0, 0], [0, 0]
    for n in NAMES:
        r = result(n)
        st[r['status']] = st.get(r['status'], 0) + 1
        for res in r['images'].values():
            ex[0] += res['stats']['exact'][0]
            ex[1] += res['stats']['exact'][1]
            ed[0] += res['stats']['edge'][0]
            ed[1] += res['stats']['edge'][1]
    print('\nstatus counts', st, 'exact', ex, 'edge', ed)
    assert st.get('EXACT_MISMATCH', 0) == 0
    assert st.get('OK', 0) >= 230                       # supported and compared (0 exact-class mismatches)
    assert ex[0] == ex[1]
    assert ed[0] >= 0.99 * ed[1]                        # 99% of the pixels within one pixel of an edge also match: the fixed-point rules are right where it is testable


@pytest.mark.parametrize('name', ['r2_t0', 'r_vary', 'r_depth_greater', 'r_ms4', 'r_mrt4', 'r_bl_alpha', 'r_st_twosided', 'r_idx16', 'r_inst', 'r_points', 'r_lines'])
def test_family_representatives_are_fully_compared(name):
    r = result(name)
    assert r['status'] == 'OK'
    assert sum(res['stats']['exact'][1] for res in r['images'].values()) > 400

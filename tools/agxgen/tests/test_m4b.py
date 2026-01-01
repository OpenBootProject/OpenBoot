# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M4b combination tests (second round): descriptions, builds with a hand-named context donor / joins, the fix-pass-1 checks, the expected images at hand-checked pixels, the sets, the tier-C status.

Hand arithmetic as in test_m4_combos.py: screen sx = x0 + (nx + 1) / 2 * w, sy = y0 + (1 - ny) / 2 * h; a pixel is addressed by its integer coordinates, its centre is (x + 0.5, y + 0.5);
every chosen pixel is asserted to lie at least 1.5 px inside or outside every triangle edge (so it is exact class, no sub-pixel rule decides it); the colour / depth / stencil expected at it is
derived from the rules in the comment above each test, not read off the rasteriser.  Depth written = znear + z (zfar - znear); D16 = round(z * 65535).
"""
import json
import os
import struct
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import blobstore, scenedesc                                              # noqa: E402
from tools.agxgen.m4 import checks as M4C, footprint, probe, run as M4RUN                  # noqa: E402
from tools.agxgen.m4b import checks, make, run                                              # noqa: E402
from tools.agxgen.refrast import render                                                      # noqa: E402

from corpus import needs_data                                                                # noqa: E402

NAMES = list(make.SPECS)
_R, _B = {}, {}

A_ = ((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7))
B_ = ((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8))
B2 = ((-0.5, -0.6), (0.8, -0.6), (0.2, 0.8))          # the second triangle of the round-1 c07
C_ = ((-0.6, -0.3), (0.7, -0.3), (0.0, 0.9))
T1 = ((-0.8, -0.8), (0.8, -0.8), (0.0, 0.8))          # vs_min vertices 0..2
T2 = ((-0.8, 0.1), (0.8, 0.1), (0.0, 0.9))            # vs_min vertices 3..5
W3 = ((0.8, -0.8), (0.0, 0.8), (-0.8, 0.1))           # vs_min vertices 1..3


def rendered(name):
    if name not in _R:
        _R[name] = render(scenedesc.from_dict(make.description(name)))
    return _R[name]


def built(name):
    if name not in _B:
        sp = make.SPECS[name]
        _B[name] = (sp,) + run.build_spec(sp)
    return _B[name]


def px(name, target, x, y):
    return rendered(name)[target].pixel_bytes(x, y)


# ---------------------------------------------------------------- independent geometry (edge functions in screen space)
def scr(p, vp):
    x0, y0, w, h = vp
    return (x0 + (p[0] + 1) / 2.0 * w, y0 + (1 - p[1]) / 2.0 * h)


def margin(tri, vp, x, y):
    t = [scr(p, vp) for p in tri]
    ar = (t[1][0] - t[0][0]) * (t[2][1] - t[0][1]) - (t[1][1] - t[0][1]) * (t[2][0] - t[0][0])
    s = 1 if ar > 0 else -1
    m = 1e9
    for i in range(3):
        a, b = t[i], t[(i + 1) % 3]
        L = ((b[0] - a[0]) ** 2 + (b[1] - a[1]) ** 2) ** 0.5
        m = min(m, s * ((b[0] - a[0]) * (y + 0.5 - a[1]) - (b[1] - a[1]) * (x + 0.5 - a[0])) / L)
    return m


def covered(tris, vp, x, y):
    """the set of triangle names that contain pixel (x, y) with a margin of 1.5 px; AssertionError when the pixel is within 1.5 px of an edge of any (it is not a safe exact-class pixel)"""
    out = set()
    for n, t in tris.items():
        m = margin(t, vp, x, y)
        assert abs(m) > 1.5, ('pixel too close to an edge of %s' % n, x, y, m)
        if m > 0:
            out.add(n)
    return out


def hexb(*v):
    return bytes(v).hex()


def q8(v):
    return int(v * 255 + 0.5)


def check_px(name, vp, tris, pts, target='color0'):
    """pts = [(x, y, expected set of covering triangles, expected hex, reason)]"""
    for x, y, cov, want, why in pts:
        assert covered(tris, vp, x, y) == set(cov), (name, x, y, why)
        got = px(name, target, x, y).hex()
        assert got == want, (name, target, x, y, got, want, why)


def f32(b):
    return struct.unpack('<f', b)[0]


def depth_at(name, x, y, want, tol=1e-6):
    assert f32(px(name, 'depth', x, y)) == pytest.approx(want, abs=tol), (name, x, y)


def bg(name, target=0):
    c = make.description(name)['targets']['color'][target]['clear']
    return hexb(*[q8(v) for v in c])


FULL = (0, 0, 64, 64)
ABC = {'A': A_, 'B': B_, 'C': C_}
# pixels of the three overlapping triangles (full viewport, 64x64): region -> pixel
R_A, R_AB, R_B, R_C, R_BC, R_AC, R_ABC = (14, 48), (30, 48), (48, 48), (30, 12), (40, 28), (24, 28), (30, 36)
RED_, GREEN_, BLUE_ = 'ff0000ff', '00ff00ff', '0000ffff'


# ---------------------------------------------------------------- the files
def test_twenty_two_descriptions():
    assert len(NAMES) == 22


def test_description_files_are_what_the_generator_writes():
    for name in NAMES:
        with open(os.path.join(make.OUT, name + '.json')) as f:
            assert f.read() == make.dumps(make.description(name)), name


@pytest.mark.parametrize('name', NAMES)
def test_description_validates_and_states_what_is_new(name):
    d = make.description(name)
    scenedesc.from_dict(d)
    assert d['provenance']['why'] and d['provenance']['captured_pass'].startswith('none')
    assert d['notes'][0].startswith('M4b combination')
    sp = make.SPECS[name]
    if not name.startswith('c'):
        assert sp.interplay, name                      # every new set says which property interactions it exercises


# ---------------------------------------------------------------- the builder: a named context donor
@needs_data
def test_check_context_refuses_what_it_cannot_serve():
    from tools.agxgen import compose
    st = probe.store()
    dd = blobstore._scene_json('r_dep_d32')
    compose.check_context(st, dd, 'r_dep_d32')
    with pytest.raises(compose.ComposeError):
        compose.check_context(st, dd, 'r_tri')                      # another pass-program key (no depth)
    with pytest.raises(compose.ComposeError):
        compose.check_context(st, blobstore._scene_json('r2_t_2pso_fs'), 'r2_t0')              # one launch, the description has two
    with pytest.raises(compose.ComposeError):
        compose.check_context(st, dd, 'r_nonexistent')


@needs_data
@pytest.mark.parametrize('S,X', [('r2_t_2pso_fs', 'r2_t_2pso_same'), ('r_tex_nearest', 'r_tri'), ('r_bl_alpha', 'r_tri'), ('r_tri', 'r_bl_alpha'), ('r_dep_d32', 'r_tri')])
def test_a_foreign_context_donor_rebuilds_these_captures_exactly(S, X):
    """the evidence that a context donor with other pipelines serves (scoreboard.evaluate with the context named: leaf diff empty, blobs, bytes, no dangling pointer, shifted round trip).  It does NOT
    hold for every pair (the M4b report: 299 of 582 sampled pairs GENERATED, the others differ in USC-heap placement / constants tables): these five are the pairs the sets rely on being right in kind"""
    from tools.agxgen import compose, scoreboard as SB
    st = probe.store()
    orig = compose.select_context
    compose.select_context = lambda store, d, exclude=(), policy=None, generated=frozenset(): (X, [X])
    try:
        nl = len(blobstore.launches_of(blobstore._scene_json(S)))
        r = SB.evaluate(S, st, indep=False, join={k: S for k in range(nl)})
    finally:
        compose.select_context = orig
    assert r['status'] == 'GENERATED' and r['n'] == 0, (S, X, r['status'], dict(r['groups']))


# ---------------------------------------------------------------- build + checks of every set
@needs_data
@pytest.mark.parametrize('name', NAMES)
def test_builds_with_zero_overrides_and_passes_the_fix1_checks(name):
    sp, d, b = built(name)
    assert not b.overrides_applied
    a = checks.check_a(sp, d, b)
    assert a['unexplained'] == [], (name, a['unexplained'])
    dang, sh_ok, sh_diff, pk = checks.fix1_checks(b, 'gen_c2_' + name, sp.nearest)
    assert dang == [] and sh_ok, (name, dang[:2], sh_diff)
    assert b.donor in probe.generated_scenes()
    if sp.join:
        assert b.composition.replaced
        for k, sc in sp.join.items():
            p = b.composition.pipelines[k]
            assert (p is not None and p[0] == sc) or (p is None and sc == b.donor), (name, k, p)                # a join of the context donor's own launch is the donor's own item


@needs_data
def test_pipeline_pairs_differ_in_pipelines_only():
    """the 'pipeline' footprint rests on captured pairs whose descriptions differ in the pipeline of one launch (vertex data none): props_diff of the pair is empty"""
    for a, b in checks.PIPELINE_PAIRS:
        da, db = probe.scene_dict(a), probe.scene_dict(b)
        assert not (footprint.props_diff(da, db) - {'vertex_data'}), (a, b)
        assert checks.pipelines_of(da) != checks.pipelines_of(db), (a, b)
    gs = checks._pair_groups(checks.PIPELINE_PAIRS)
    assert gs                                                       # the captured pairs do differ in typed fields (the write mask, the later launch's stream records)


@needs_data
def test_number_and_primitive_pairs_are_one_property_pairs():
    for a, b in checks.NUMBER_PAIRS:
        da, db = probe.scene_dict(a), probe.scene_dict(b)
        assert checks.pipelines_of(da)[0] == checks.pipelines_of(db)[0]
        assert len(da['draws']) != len(db['draws'])
    for a, b in checks.PRIMITIVE_PAIRS:
        da, db = probe.scene_dict(a), probe.scene_dict(b)
        assert blobstore.scene_key(da, None, True) == blobstore.scene_key(db, None, True)
        assert {x['primitive'] for x in da['draws']} != {x['primitive'] for x in db['draws']}


@needs_data
def test_round_one_tier_c_status():
    """buildable now: c07 / c08 / c13 (the join of M3f); the other ten still lack an ITEM, named by the refusal"""
    for n in ('c01_depth_blend_2draw', 'c02_depth_blend_msaa4_2draw', 'c03_msaa4_depth', 'c04_mrt4_writemasks', 'c05_tex_depth', 'c06_tex_blend', 'c09_stencil_nocolour_mask', 'c10_bgra8_blend_depth',
              'c11_inst_depth', 'c12_msaa4_blend'):
        from tools.agxgen.m4 import make as M4
        with pytest.raises(Exception) as e:
            M4C.build_dict(M4.description(n))
        assert 'no pass with this key' in str(e.value) or 'no pipeline' in str(e.value), n
    for n in ('c07_depth_cmp3', 'c08_bias_equal3', 'c13_strip_depth', 'c01_depth_blend_2draw'):
        assert n in make.SPECS


@needs_data
def test_the_compiled_items_do_not_depend_on_the_depth_format():
    """census behind blobstore.instance_keys(depth_free=True): in the store, pipelines with the same instance key but another depth / stencil format (five classes: vs_main + fs_vary, vs_min + fs_min, ...)
    have identical vertex / fragment ESL blocks, code, constants and CF tables (the fragment-record words are not compared: they differ inside one depth class too)"""
    import collections
    import json
    st = probe.store()
    grp = collections.defaultdict(list)
    for n in sorted(probe.generated_scenes()):
        sd = blobstore._scene_json(n)
        if sd is None or not sd.get('draws'):
            continue
        ik = blobstore.instance_keys(sd, True)
        b = st.bundle(n)
        if len(b.pipelines) != len(ik):
            continue
        for k, key in enumerate(ik):
            p = b.pipelines[k]
            grp[key].append(((sd['pipelines'][0].get('depth_format'), sd['pipelines'][0].get('stencil_format')), tuple(b.items[p[x]].name for x in ('vs_esl', 'fs_esl', 'vs_code', 'fs_code', 'vs_const', 'fs_const', 'cf_table') if x in p)))
    multi = [v for v in grp.values() if len({d for d, _ in v}) > 1]
    assert len(multi) >= 5
    for v in multi:
        assert len({items for _, items in v}) == 1, v


@needs_data
@pytest.mark.parametrize('S,D', [('r_dep_d32', 'r_bl_off'), ('r_bl_off', 'r_dep_d32'), ('r_st_repl_ne', 'r_dep_d16'), ('r_tri2', 'r_dep_d32'), ('r2_t0', 'r2_t_vp_depth'), ('r2_t_vp_depth', 'r2_t0'), ('r3_ms4_depth', 'r3_ms4_resolve')])
def test_a_depth_free_join_rebuilds_these_captures_exactly(S, D):
    """scoreboard.evaluate of S with its launch joined from D, a scene whose pipeline differs only in the depth / stencil format (build(..., depth_free=True)): GENERATED with every check (160 such pairs were
    run for the report: 151 GENERATED, 9 refused by the known GAP0 rule of the r2_geo scenes)"""
    from tools.agxgen import build as B, scoreboard as SB
    orig = B.build
    B.build = lambda *a, **k: orig(*a, depth_free=True, **k)
    try:
        r = SB.evaluate(S, probe.store(), indep=False, join={0: D})
    finally:
        B.build = orig
    assert r['status'] == 'GENERATED' and r['n'] == 0, (S, D, r['status'], dict(r['groups']))
    assert D in r['composition']


# ---------------------------------------------------------------- hand-checked pixels
# C01: depth test less + alpha blend (src_alpha, one_minus_src_alpha; alpha out = src alpha 0.4 = 102), clear black.  Draw 0: A green (0,1,0,.4) z .3; draw 1: B red (1,0,0,.4) z .7.
# A only: green over black: g = .4 -> 102 (0x66): 00660066.  A and B: B's z 0.7 < 0.3 fails: the pixel stays 00660066 (the blend is not applied where the depth test fails).  B only: red over black: 66000066.
def test_c01():
    n = 'c01_depth_blend_2draw'
    A1 = ((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8))
    tris = {'A': A1, 'B': B_}
    check_px(n, FULL, tris, [(18, 36, 'A', '00660066', 'A only: green blended over black'), (30, 44, 'AB', '00660066', 'B fails the depth test: no second blend'), (40, 24, 'B', '66000066', 'B only: red blended'),
                             (2, 2, '', '000000ff', 'outside')])
    depth_at(n, 18, 36, 0.3)
    depth_at(n, 30, 44, 0.3)
    depth_at(n, 40, 24, 0.7)

# C07 (A z 0.4 red less, B2 z 0.6 green greater_equal, C z 0.5 blue not_equal; clear depth 1.0):  A passes everywhere it covers (0.4 < 1.0); B2 fails over the clear (0.6 >= 1.0 false) and passes over A's 0.4
# (0.6 >= 0.4), writing 0.6; C passes wherever the stored value is not 0.5, i.e. everywhere (1.0, 0.4, 0.6), writing 0.5.
def test_c07():
    n = 'c07_depth_cmp3'
    tris = {'A': A_, 'B': B2, 'C': C_}
    pts = [(13, 48, 'A', RED_, 'A only'), (30, 48, 'AB', GREEN_, 'A then B2 over it'), (48, 48, 'B', bg(n), 'B2 over the clear depth fails'), (30, 12, 'C', BLUE_, 'C only'),
           (22, 28, 'AC', BLUE_, 'C over A'), (40, 28, 'BC', BLUE_, 'B2 failed, C over the clear'), (30, 32, 'ABC', BLUE_, 'C over all')]
    check_px(n, FULL, tris, pts)
    for x, y, d in ((13, 48, 0.4), (30, 48, 0.6), (48, 48, 1.0), (30, 12, 0.5), (22, 28, 0.5), (40, 28, 0.5), (30, 32, 0.5)):
        depth_at(n, x, y, d)


# C08: three copies of A at z 0.5.  Draw 0 (less, write): red, depth 0.5.  Draws 1 and 2 (depth equal, no write) use a raster state with constant bias -1e6: the biased z is 0.5 - 1e6 * 2^-24
# = 0.4404 (the unit of a 32-bit float depth in [0.5, 1) is 2^-24), not equal to the stored 0.5: both fail; with the bias lost the equal test would pass and blue would show.
def test_c08():
    n = 'c08_bias_equal3'
    check_px(n, FULL, {'A': A_}, [(14, 48, 'A', RED_, 'only the first draw survives'), (24, 28, 'A', RED_, 'only the first draw survives'), (50, 10, '', bg(n), 'outside')])
    depth_at(n, 14, 48, 0.5)
    depth_at(n, 50, 10, 1.0)


def bary(tri, cols, x, y):
    t = [scr(p, FULL) for p in tri]
    px_, py_ = x + 0.5, y + 0.5
    d = (t[1][1] - t[2][1]) * (t[0][0] - t[2][0]) + (t[2][0] - t[1][0]) * (t[0][1] - t[2][1])
    l0 = ((t[1][1] - t[2][1]) * (px_ - t[2][0]) + (t[2][0] - t[1][0]) * (py_ - t[2][1])) / d
    l1 = ((t[2][1] - t[0][1]) * (px_ - t[2][0]) + (t[0][0] - t[2][0]) * (py_ - t[2][1])) / d
    l2 = 1 - l0 - l1
    return [l0 * cols[0][i] + l1 * cols[1][i] + l2 * cols[2][i] for i in range(4)]


# C13: strip of five vertices v0 red (-.8,-.8), v1 green (-.8,.8), v2 blue (0,-.8), v3 yellow (0,.8), v4 magenta (.8,-.8) with depth less, z 0.5: triangles (v0 v1 v2), (v2 v1 v3), (v2 v3 v4);
# colour = barycentric mix of the three vertex colours (affine, w = 1), compared within 1 code (the hand mix is exact arithmetic, the hardware 8-bit sub-pixel weights are not)
def test_c13():
    n = 'c13_strip_depth'
    R, G, B, Y, M = (1, 0, 0, 1), (0, 1, 0, 1), (0, 0, 1, 1), (1, 1, 0, 1), (1, 0, 1, 1)
    v = [(-0.8, -0.8), (-0.8, 0.8), (0.0, -0.8), (0.0, 0.8), (0.8, -0.8)]
    for tri, cols, (x, y) in (((v[0], v[1], v[2]), (R, G, B), (12, 51)), ((v[2], v[1], v[3]), (B, G, Y), (25, 25)), ((v[2], v[3], v[4]), (B, Y, M), (41, 48))):
        assert margin(tri, FULL, x, y) > 1.5
        want = [q8(c) for c in bary(tri, cols, x, y)]
        got = list(px(n, 'color0', x, y))
        assert all(abs(a - b) <= 1 for a, b in zip(got, want)), (x, y, got, want)
        depth_at(n, x, y, 0.5)
    assert px(n, 'color0', 60, 10).hex() == bg(n)
    depth_at(n, 60, 10, 1.0)


# G01: draws less+write A(z .5 red), less_equal WITHOUT write B(z .3 green), less+write C(z .4 blue); clear depth 1.0.
def test_g01():
    n = 'g01_depth_write_toggle'
    pts = [(R_A, 'A', RED_, .5), (R_AB, 'AB', GREEN_, .5), (R_B, 'B', GREEN_, 1.0), (R_C, 'C', BLUE_, .4), (R_BC, 'BC', BLUE_, .4), (R_AC, 'AC', BLUE_, .4), (R_ABC, 'ABC', BLUE_, .4)]
    # A only: red 0.5.  A and B: B passes (0.3 <= 0.5), green, depth stays 0.5.  B only: green, depth stays 1.0 (no write).  C only: blue 0.4.  B and C: B wrote no depth, so C (0.4 < 1.0) passes: blue 0.4
    # (with a depth write in B the 0.4 would fail against 0.3 and green would stay).  A and C: 0.4 < 0.5: blue.  All three: blue 0.4.
    for (x, y), cov, col_, d in pts:
        check_px(n, FULL, ABC, [(x, y, cov, col_, '')])
        depth_at(n, x, y, d)


# G02: 128x128, viewport (16,8,96,100) z 0.1..0.9, scissor x 30..89, y 12..97.  Depth written = 0.1 + 0.8 z: A 0.5, B 0.66 (z .7), C 0.58 (z .6).  draws: less (A), greater (B), less_equal (C); clear 1.0.
def test_g02():
    n = 'g02_depth128_three_draws_vp_scissor'
    vp = (16, 8, 96, 100)
    # A only: red 0.5.  AB: B greater (0.66 > 0.5) green 0.66.  B only: 0.66 > 1.0 false: clear.  C only: 0.58 <= 1.0 blue 0.58.  AC: 0.58 <= 0.5 false: red 0.5.  BC: B failed, C passes: blue 0.58.
    # ABC: A 0.5, B 0.66 passes, C 0.58 <= 0.66 passes: blue 0.58
    pts = [(40, 83, 'A', RED_, .5), (60, 83, 'AB', GREEN_, .66), (88, 83, 'B', bg(n), 1.0), (62, 28, 'C', BLUE_, .58), (52, 48, 'AC', RED_, .5), (78, 63, 'BC', BLUE_, .58), (60, 68, 'ABC', BLUE_, .58)]
    for x, y, cov, col_, d in pts:
        check_px(n, vp, ABC, [(x, y, cov, col_, '')])
        assert 30 <= x < 90 and 12 <= y < 98
        depth_at(n, x, y, d, 1e-6)
    # scissor: B's right part, x >= 90, is outside the scissor (B reaches sx = 16 + 0.9 * 96 = 102.4 at its bottom-right vertex): clear colour although B covers it
    assert px(n, 'color0', 92, 83).hex() == bg(n) and covered({'B': B_}, vp, 92, 83) == {'B'}


# G03: strips on a depth pass, viewport (2,4,60,56): sx = 32 + 30 x, sy = 32 - 28 y; back culling with ccw front.  Strip 1 (z .3 red, less): triangles (v0 v1 v2) and (v2 v1 v3)... both ccw, kept;
# the third (v2 v3 v4) is cw: culled.  Strip 2 (z .6 green, greater_equal): passes only where strip 1 wrote 0.3 (0.6 >= 0.3), fails over the clear 1.0.
def test_g03():
    n = 'g03_strip_depth_two_draws_cull'
    vp = (2, 4, 60, 56)
    tris = {'a': ((-0.8, -0.8), (0.0, -0.8), (-0.8, 0.8)), 'b': ((0.0, -0.8), (0.0, 0.8), (-0.8, 0.8)), 'c': ((-0.8, 0.8), (0.0, 0.8), (0.8, -0.8)),
            'q': ((-0.9, -0.2), (0.9, -0.2), (-0.9, 0.5)), 'r': ((0.9, -0.2), (0.9, 0.5), (-0.9, 0.5))}
    pts = [(20, 48, 'a', RED_, .3, 'strip 1, first triangle'), (26, 29, 'bq', GREEN_, .6, 'strip 1 second triangle under strip 2: greater_equal passes over 0.3'),
           (44, 40, 'c', bg(n), 1.0, 'the culled third triangle of strip 1'), (47, 26, 'r', bg(n), 1.0, 'strip 2 right half over the clear depth: 0.6 >= 1.0 fails')]
    for x, y, cov, col_, d, why in pts:
        assert 6 <= x < 58 and 6 <= y < 56
        check_px(n, vp, tris, [(x, y, cov, col_, why)])
        depth_at(n, x, y, d)


# G04: d32s8; clear depth 1.0, stencil 0.  A z .5 red less/write, stencil replace ref 1.  B z .7 green less/write, depth-fail op increment_clamp.  C z .3 blue less/write, stencil equal ref 2, pass increment_wrap.
def test_g04():
    n = 'g04_d32s8_depth_fail_stencil_chain'
    # A only: red, 0.5, stencil 1.  AB: B's 0.7 < 0.5 fails: depth fail -> stencil 1 -> 2, colour stays red, depth 0.5.  B only: green 0.7, stencil 0 (pass op keep).  C only: stencil 0 != 2: fails, clear, 1.0, 0.
    # BC: green 0.7 stencil 0, C fails the stencil test.  AC: stencil 1 != 2: red stays.  ABC: stencil 2 == 2 and 0.3 < 0.5: blue 0.3, pass op increment_wrap -> 3.
    pts = [(R_A, 'A', RED_, .5, 1), (R_AB, 'AB', RED_, .5, 2), (R_B, 'B', GREEN_, .7, 0), (R_C, 'C', bg(n), 1.0, 0), (R_BC, 'BC', GREEN_, .7, 0), (R_AC, 'AC', RED_, .5, 1), (R_ABC, 'ABC', BLUE_, .3, 3)]
    for (x, y), cov, col_, d, st in pts:
        check_px(n, FULL, ABC, [(x, y, cov, col_, '')])
        depth_at(n, x, y, d)
        assert px(n, 'stencil', x, y)[0] == st, (x, y, px(n, 'stencil', x, y))


# G05: 4x multisampled depth, draws less (A .5 red), greater (B .7 green), equal (C .5 blue); the resolved colour of fully covered pixels.
def test_g05():
    n = 'g05_ms4_depth_three_draws'
    # A only red.  AB: 0.7 > 0.5 green.  B only: 0.7 > 1.0 false.  C only: 0.5 == 1.0 false.  AC: C equals A's 0.5 (both z are exactly 0.5): blue.  BC: B fails, C fails.  ABC: A .5, B .7 passes, C .5 == .7 false: green.
    pts = [(R_A, 'A', RED_), (R_AB, 'AB', GREEN_), (R_B, 'B', bg(n)), (R_C, 'C', bg(n)), (R_BC, 'BC', bg(n)), (R_AC, 'AC', BLUE_), (R_ABC, 'ABC', GREEN_)]
    for (x, y), cov, col_ in pts:
        check_px(n, FULL, ABC, [(x, y, cov, col_, '')])


# G06: blend src_alpha / one_minus_src_alpha, alpha out = src alpha 0.4 (102); clear (0.4, 0.2, 0.6, 1) = (102, 51, 153, 255); strip 1 red a .4: x -0.8..0.2, y -0.7..0.7; strip 2 green a .4: x -0.2..0.8, y -0.5..0.9.
def test_g06():
    n = 'g06_blend_strips_two_draws'
    # red over clear: r = 1 * .4 + 102/255 * .6 = .64 -> 163.2 -> 163;  g = .2 * .6 = .12 -> 30.6 -> 31;  b = .6 * .6 = .36 -> 91.8 -> 92;  a 102
    # green over that: r = (163/255) * .6 = .3835 -> 97.8 -> 98;  g = .4 + (31/255) * .6 = .4729 -> 120.6 -> 121;  b = (92/255) * .6 = .2165 -> 55.2 -> 55
    # green over clear: r = .4 * .6 = .24 -> 61.2 -> 61;  g = .4 + .2 * .6 = .52 -> 132.6 -> 133;  b = .36 -> 91.8 -> 92
    assert bg(n) == '663399ff'
    for x, y, want in ((15, 30, hexb(163, 31, 92, 102)), (32, 25, hexb(98, 121, 55, 102)), (50, 20, hexb(61, 133, 92, 102)), (60, 60, bg(n))):
        assert px(n, 'color0', x, y).hex() == want, (x, y)
    # geometry: s1 x 6.4..38.4, y 9.6..54.4; s2 x 25.6..57.6, y 3.2..48
    s1 = {'s1a': ((-0.8, -0.7), (-0.8, 0.7), (0.2, -0.7)), 's1b': ((-0.8, 0.7), (0.2, 0.7), (0.2, -0.7)), 's2a': ((-0.2, -0.5), (-0.2, 0.9), (0.8, -0.5)), 's2b': ((-0.2, 0.9), (0.8, 0.9), (0.8, -0.5))}
    assert covered(s1, FULL, 15, 30) & {'s1a', 's1b'} and not covered(s1, FULL, 15, 30) & {'s2a', 's2b'}
    assert covered(s1, FULL, 32, 25) & {'s1a', 's1b'} and covered(s1, FULL, 32, 25) & {'s2a', 's2b'}
    assert not covered(s1, FULL, 50, 20) & {'s1a', 's1b'} and covered(s1, FULL, 50, 20) & {'s2a', 's2b'}


# G07: four targets (fs_mrt: t0 = vertex colour, t1 = (g, b, r, a), t2 = (u, v, .25, 1) with u = v = 0, t3 = (.1, .2, .3, .4) -> float32 products 25.50000038, 76.5000030 round up: 26, 51, 77, 102); scissor (12,10,40,40);
# A red then B green (draw order, no depth); clear (.33, .66, .11, 1) = (84.15, 168.3, 28.05, 255) -> (84, 168, 28, 255)
def test_g07():
    n = 'g07_mrt4_two_draws'
    tris = {'A': A_, 'B': B_}
    c = hexb(84, 168, 28, 255)
    red = ['ff0000ff', '0000ffff', '000040ff', '1a334d66']
    green = ['00ff00ff', 'ff0000ff', '000040ff', '1a334d66']
    for (x, y), cov, want in (((14, 48), 'A', red), ((48, 48), 'B', green), ((30, 48), 'AB', green), ((14, 52), 'A', [c] * 4), ((8, 20), '', [c] * 4)):
        assert covered(tris, FULL, x, y) == set(cov)
        for k in range(4):
            assert px(n, 'color%d' % k, x, y).hex() == want[k], (x, y, k)


# G08: D16, viewport (4,2,56,60); A z .25 red less, B z .75 green greater, C z .55 blue less_equal; D16 = round(z * 65535): .25 -> 16384 (0x4000), .75 -> 49151 (0xbfff), .55 -> 36044 (0x8ccc).
def test_g08():
    n = 'g08_depth16_three_draws'
    vp = (4, 2, 56, 60)
    # A only: red 0x4000.  AB: green 0xbfff (greater than 0x4000).  B only: 0xbfff > 0xffff false.  C only: blue 0x8ccc.  AC: 0x8ccc <= 0x4000 false: red.  BC: B failed: C passes: blue 0x8ccc.
    # ABC: B 0xbfff, C 0x8ccc <= 0xbfff: blue 0x8ccc.  Depth bytes little endian.
    pts = [(18, 44, 'A', RED_, 0x4000), (30, 44, 'AB', GREEN_, 0xbfff), (46, 44, 'B', bg(n), 0xffff), (30, 12, 'C', BLUE_, 0x8ccc), (24, 28, 'AC', RED_, 0x4000), (38, 28, 'BC', BLUE_, 0x8ccc),
           (30, 36, 'ABC', BLUE_, 0x8ccc)]
    for x, y, cov, col_, d in pts:
        check_px(n, vp, ABC, [(x, y, cov, col_, '')])
        assert px(n, 'depth', x, y) == struct.pack('<H', d), (x, y, px(n, 'depth', x, y).hex(), hex(d))


# G09: depth only 96x80, viewport z .25...75: written 0.25 + 0.5 z: A .5, B .6 (z .7), C .45 (z .4); draws less (A), greater (B), not_equal (C); clear 1.0.
def test_g09():
    n = 'g09_depthonly_96x80_three_draws'
    vp = (0, 0, 96, 80)
    assert 'color0' not in rendered(n)
    # A only .5.  AB: .6 > .5: .6.  B only: .6 > 1.0 false: 1.0.  C only: .45 != 1.0: .45.  AC: .45 != .5: .45.  BC: B failed; C passes: .45.  ABC: .5 -> .6 -> .45 != .6: .45
    pts = [(21, 60, 'A', .5), (42, 60, 'AB', .6), (72, 60, 'B', 1.0), (45, 16, 'C', .45), (36, 32, 'AC', .45), (60, 40, 'BC', .45), (45, 40, 'ABC', .45)]
    for x, y, cov, d in pts:
        assert covered(ABC, vp, x, y) == set(cov), (x, y)
        depth_at(n, x, y, d, 1e-6)


# G10: stencil8 + colour; clear stencil 1.  A: invert -> 0xfe.  B: decrement_wrap, write mask 0x0f: new = (old & 0xf0) | (dec(old) & 0x0f).  C: replace ref 0x2c, write mask 0xf0: new = (old & 0x0f) | 0x20.
def test_g10():
    n = 'g10_s8_three_draws_invert_dec_replace'
    # A only 0xfe.  AB: 0xfe -> low nibble 0xe - 1 = 0xd: 0xfd.  B only: 1 -> low nibble 1 - 1 = 0: 0x00.  C only: (1 & 0x0f) | 0x20 = 0x21.  AC: (0xfe & 0x0f) | 0x20 = 0x2e.  BC: 0x00 -> 0x20.
    # ABC: 0xfd -> (0xfd & 0x0f) | 0x20 = 0x2d.  Colour: the last covering draw wins (no depth): red, green, blue.
    pts = [(R_A, 'A', RED_, 0xfe), (R_AB, 'AB', GREEN_, 0xfd), (R_B, 'B', GREEN_, 0x00), (R_C, 'C', BLUE_, 0x21), (R_AC, 'AC', BLUE_, 0x2e), (R_BC, 'BC', BLUE_, 0x20), (R_ABC, 'ABC', BLUE_, 0x2d)]
    for (x, y), cov, col_, st in pts:
        check_px(n, FULL, ABC, [(x, y, cov, col_, '')])
        assert px(n, 'stencil', x, y)[0] == st, (x, y, px(n, 'stencil', x, y).hex(), hex(st))


def pos(x, y):
    """fs_pos at pixel (x, y): (x + .5) / 64, (y + .5) / 64, .25, 1 -> 8 bit (clamped)"""
    return hexb(min(255, q8((x + 0.5) / 64)), min(255, q8((y + 0.5) / 64)), 64, 255)


BLUE2, ORANGE = '4080ffff', 'ff8040ff'                    # fs_min2 (.25, .5, 1, 1), fs_min (1, .5, .25, 1): 0.5 * 255 = 127.5 rounds up to 128 as in the captured r2_t_2pso_fs / r2_t0
CLEAR_H = '11223344'                                       # (0.0667, 0.1333, 0.2, 0.2667) of the 2pso scenes


# H01: launch 0 = vs_min + fs_pos draws T1 (vertices 0..2), launch 1 = vs_min + fs_min2 draws T2 (3..5) over it.
def test_h01():
    n = 'h01_fspos_then_fs2'
    tris = {'1': T1, '2': T2}
    assert bg(n) == CLEAR_H
    check_px(n, FULL, tris, [(32, 45, '1', pos(32, 45), 'T1 only: the position gradient'), (14, 26, '2', BLUE2, 'T2 only'), (32, 20, '12', BLUE2, 'T2 over T1: launch 1 draws later'), (2, 2, '', CLEAR_H, 'outside')])
    assert pos(32, 45) == '81b540ff'


# H02: launch 0 = pipeline with colour write mask none draws T1 (nothing is written), launch 1 = fs_min2 draws T2.
def test_h02():
    n = 'h02_wmask_none_then_fs2'
    tris = {'1': T1, '2': T2}
    check_px(n, FULL, tris, [(32, 45, '1', CLEAR_H, 'T1 only: the write-masked draw leaves the clear colour'), (14, 26, '2', BLUE2, 'T2 only'), (32, 20, '12', BLUE2, 'T2'), (2, 2, '', CLEAR_H, 'outside')])


# H03: viewport (6,10,40,36), scissor x 5..41, y 9..37.  Launch 0 = fs_min2 draws T2 (vertices 3..5), launch 1 = vs_min2 + fs_pos draws T1 over it; fs_pos colours by FRAMEBUFFER position.
def test_h03():
    n = 'h03_fs2_then_fspos_vs2_vp_scissor'
    vp = (6, 10, 40, 36)
    tris = {'1': T1, '2': T2}
    check_px(n, vp, tris, [(26, 32, '1', pos(26, 32), 'T1 only: gradient by framebuffer position'), (15, 24, '2', BLUE2, 'T2 only'), (26, 22, '12', pos(26, 22), 'T1 (launch 1) over T2'),
                           (26, 40, '1', CLEAR_H, 'T1 below the scissor (y 40 >= 38)')])
    assert pos(26, 32) == '6a8140ff' and pos(26, 22) == '6a5a40ff'


# H04: scissor (16,16,32,32).  Launch 0 = vs_min2 + fs_min draws T1 (orange), launch 1 = fs_min2 draws T2 (blue).
def test_h04():
    n = 'h04_vs2_then_fs2_scissor32'
    tris = {'1': T1, '2': T2}
    check_px(n, FULL, tris, [(32, 45, '1', ORANGE, 'T1 only inside the scissor'), (18, 26, '2', BLUE2, 'T2 only'), (32, 20, '12', BLUE2, 'T2 over T1'), (14, 52, '1', CLEAR_H, 'T1 outside the scissor')])


# H05: viewport (8,6,48,50), scissor x 7..47, y 9..45; launches A (T1 orange), B (T2 blue), A (vertices 1..3 orange) in this order.
def test_h05():
    n = 'h05_three_launches_a_b_a_scissor_vp'
    vp = (8, 6, 48, 50)
    tris = {'1': T1, '2': T2, 'w': W3}
    check_px(n, vp, tris, [(32, 45, '1', ORANGE, 'T1 only'), (40, 24, '2', BLUE2, 'T2 only (outside T1 and the third window)'), (32, 20, '12w', ORANGE, 'all three: the third launch draws last'),
                           (32, 48, '1', CLEAR_H, 'T1 below the scissor (y 48 >= 46)')])


# H06: 128x128; fs_pos divides by the constant 64: x >= 64 or y >= 64 saturates to 255.  T1: (12.8,115.2) (115.2,115.2) (64,12.8); T2: (12.8,57.6) (115.2,57.6) (64,6.4).
def test_h06():
    n = 'h06_fspos_then_fs2_128'
    vp = (0, 0, 128, 128)
    tris = {'1': T1, '2': T2}
    check_px(n, vp, tris, [(50, 60, '1', pos(50, 60), 'T1 only, below T2: unsaturated gradient'), (80, 100, '1', 'ffff40ff', 'T1 only, both channels saturated'), (28, 54, '2', BLUE2, 'T2 only'), (64, 40, '12', BLUE2, 'T2 over T1'),
                           (3, 3, '', CLEAR_H, 'outside')])
    assert pos(50, 60) == 'c9f140ff'


# H07: 192x192; launch 0 write mask none draws T1 (nothing); launch 1 vs_min2 + fs_pos draws T1: the gradient (x + .5) / 64 saturates beyond 64.
def test_h07():
    n = 'h07_wmask_none_then_pos_192'
    vp = (0, 0, 192, 192)
    check_px(n, vp, {'1': T1}, [(35, 170, '1', pos(35, 170), 'gradient, green saturated'), (5, 5, '', CLEAR_H, 'outside')])
    assert pos(35, 170) == '8dff40ff'


# H08: launch 0 = fs_pos (joined) draws T1, launch 1 = fs_min (joined, later launch of 2pso_same) draws T2 over it; context donor 2pso_vs.
def test_h08():
    n = 'h08_fspos_then_min_two_joins'
    tris = {'1': T1, '2': T2}
    check_px(n, FULL, tris, [(32, 45, '1', pos(32, 45), 'T1 only'), (14, 26, '2', ORANGE, 'T2 only'), (32, 20, '12', ORANGE, 'T2 over T1'), (2, 2, '', CLEAR_H, 'outside')])


# ---------------------------------------------------------------- sets
@needs_data
def test_sets_are_written_with_counts_and_files(tmp_path):
    r = run.write_spec('h01_fspos_then_fs2', str(tmp_path))
    for ext in ('.rpl', '.crc', '.exp', '.txt', '.json', '.rgba', '.mask'):
        assert os.path.exists(str(tmp_path / ('gen_c2_h01_fspos_then_fs2' + ext))), ext
    lg = r['legend']['color0']
    assert sum(lg['exact'].values()) + sum(lg['edge'].values()) == 64 * 64 - lg['classes']['approx'] - lg['classes']['undef']
    assert lg['exact'][CLEAR_H] > 1000 and lg['exact'][BLUE2] > 100
    txt = open(str(tmp_path / 'gen_c2_h01_fspos_then_fs2.txt')).read()
    assert 'legend color0' in txt and 'pass-program key with these pipelines' in txt
    h = r['honesty']
    assert h['launches'][0].startswith('r2_t_fspos') and h['launches'][1] == 'own'
    assert h['pass_key_with_pipelines'][0].startswith('yes') and h['pass_key_with_pipelines'][1].startswith('yes')

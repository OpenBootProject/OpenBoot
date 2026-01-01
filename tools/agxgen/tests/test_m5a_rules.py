# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M5a: rules applied from the answers Q16..Q20 of static analysis 3 (2026-11-21T15:4xZ), the open-questions list.  Each test names the answer item."""
import json
import os

import pytest

import rules
import scenedesc
from corpus import needs_data
from passes import all_passes

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(os.path.dirname(HERE), 'scenes')


class _Pl(object):
    def __init__(self, w, h, vp, scissors=()):
        class R(object):
            pass
        self.raster = R()
        self.raster.viewports = [vp]
        self.raster.scissors = list(scissors)
        self.width, self.height = w, h


def _vp(x, y, w, h):
    return scenedesc.Viewport(x=x, y=y, w=w, h=h, znear=0.0, zfar=1.0)


def test_q17_1_viewport_narrows_the_region_clip():
    """Q17 item 1 (P, ClipRectContextGen3::updateClipRegions): the clip rect is viewport intersected with scissor and render area; a 64x64 viewport on 256x256 gives max 1, not 7"""
    rc = rules.region_clip(_Pl(256, 256, _vp(0, 0, 64, 64)))
    assert (rc['region_clip.min_x'], rc['region_clip.max_x'], rc['region_clip.min_y'], rc['region_clip.max_y']) == (0, 1, 0, 1)
    rc = rules.region_clip(_Pl(256, 256, _vp(96, 64, 64, 64)))
    assert (rc['region_clip.min_x'], rc['region_clip.max_x'], rc['region_clip.min_y'], rc['region_clip.max_y']) == (3, 4, 2, 3)
    assert rules.scissor_entry(_Pl(256, 256, _vp(0, 0, 64, 64))) is None            # 32-aligned on every edge: no scissor entry
    assert rules.scissor_entry(_Pl(256, 256, _vp(0, 0, 60, 64))) is not None


@needs_data
def test_q17_1_census_region_clip_and_scissor_entry_over_the_captured_draw_passes():
    """every single-viewport captured draw pass: region clip of the first PppViewport = rule from viewport, scissor and render area; scissor_valid of PppIpf = not 32-aligned"""
    n = 0
    for name, s, r, p in all_passes():
        d = scenedesc.load(os.path.join(SCENES, name + '.json'))
        if not d.draws or d.draws[0].kind != 'draw':
            continue
        rs = d.raster_states[d.draws[0].raster]
        recs = [b.record for b in p.stream.blocks if type(b.record).__name__ == 'PppViewport']
        ipf = [b.record for b in p.stream.blocks if type(b.record).__name__ == 'PppIpf']
        if len(rs.viewports) != 1 or len(recs) != 1 or not ipf:
            continue
        pl = _Pl(d.targets.width, d.targets.height, rs.viewports[0], rs.scissors or ())
        want = rules.region_clip(pl)
        rc = recs[0].region_clip
        assert {'region_clip.min_x': rc.min_x, 'region_clip.min_y': rc.min_y, 'region_clip.max_x': rc.max_x, 'region_clip.max_y': rc.max_y} == want, name
        assert bool(ipf[0].scissor_valid) == (rules.scissor_entry(pl) is not None), name
        n += 1
    assert n >= 150


@needs_data
def test_q19_e_program_heap_size_census():
    """Q19 item E (U for the cause, H by census): 0x3c000 in every multisampled scene with one heap item, 0x70000 in every other one; the rule agrees with the donor's heap item in n of n"""
    import blobstore
    st = blobstore.Store().load()
    n_ms = n_other = 0
    for name in sorted(st.scenes):
        try:
            b = st.bundle(name)
        except Exception:
            continue
        heaps = [it.length for it in b.items.values() if it.family == 'heap' and it.role.startswith('HEAP_')]
        if len(heaps) != 1:
            continue
        d = scenedesc.load(os.path.join(SCENES, name + '.json'))
        samples = max([c.samples for c in d.targets.color] + [d.targets.depth.samples if d.targets.depth else 1])
        assert heaps[0] == rules.program_heap_size(samples), (name, samples, hex(heaps[0]))
        if samples > 1:
            n_ms += 1
        else:
            n_other += 1
    assert (n_ms, n_other) == (20, 229)


def test_q19_e_the_builder_takes_the_heap_size_from_the_rule():
    import compose
    class It(object):
        family, role, length = 'heap', 'HEAP_x', 0x70000
    class Bun(object):
        items = {'a': It()}
    assert compose.pool_sizes(Bun(), 0x3c000) != {} and compose.pool_sizes(Bun(), 0x70000) == {} and compose.pool_sizes(Bun()) == {}


@needs_data
def test_q16_b_tile_background_flag_census_primitives_below_five():
    """Q16 item (b) / hardware fact (P, driver endRenderPassCommon): tile_bg_program_flag = at least one counted draw, count known (no indirect / mesh / patch draw) and the sum of
    primitives * instances < 5.  Census over every captured pass with at least one draw: the flag of the capture equals the rule except the tile dispatch r2_tile_fn (234 scenes: 233 + 1 exception)"""
    n = bad = 0
    exceptions = []
    for name, s, r, p in all_passes():
        d = scenedesc.load(os.path.join(SCENES, name + '.json'))
        if not d.draws:
            continue
        n += 1
        if rules.primitive_count_flag(d) != bool(p.submit.user.tile_bg_program_flag):
            bad += 1
            exceptions.append(name)
    assert n >= 220, n
    assert exceptions == ['r2_tile_fn'], (n, exceptions)


def test_q16_b_primitive_count_of_a_draw():
    D = scenedesc.Draw
    def dr(kind='draw', primitive='triangles', n=3, inst=1, idx=None):
        return type('D', (), dict(kind=kind, primitive=primitive, vertex_count=n, instance_count=inst, indirect=None, index=idx))()
    assert rules.draw_primitives(dr(n=3)) == 1 and rules.draw_primitives(dr(n=6, inst=2)) == 4
    assert rules.draw_primitives(dr(primitive='points', n=4)) == 4 and rules.draw_primitives(dr(primitive='lines', n=5)) == 2
    assert rules.draw_primitives(dr(primitive='line_strip', n=4)) == 3 and rules.draw_primitives(dr(primitive='triangle_strip', n=5)) == 3
    assert rules.draw_primitives(dr(primitive='triangle_strip', n=1)) == 0


def _dd_with_fs(src, a2c=False):
    d = json.load(open(os.path.join(SCENES, 'r2_t0.json')))
    fs = d['pipelines'][0]['fs']
    d['shaders'][fs]['source'] = src
    d['pipelines'][0]['alpha_to_coverage'] = a2c
    return d


def test_q20_a_depth_free_join_is_refused_for_a_fragment_function_that_touches_depth_or_coverage():
    """Q20 item A (H, hardware fact): depth output, discard, sample mask and alpha to coverage make the compiled code depend on the depth format: no join across the format"""
    import compose
    plain = 'fragment float4 f() { return float4(1); }'
    assert compose.depth_join_blocked(_dd_with_fs(plain), 0) == ''
    for src, what in (('struct O { float4 c [[color(0)]]; float z [[depth(any)]]; };', 'depth output'), ('if (x) discard_fragment();', 'discard'), ('uint m [[sample_mask]];', 'sample mask')):
        assert what in compose.depth_join_blocked(_dd_with_fs(src), 0)
    assert 'alpha to coverage' in compose.depth_join_blocked(_dd_with_fs(plain, True), 0)


@needs_data
@pytest.mark.parametrize('scene,w,h', [('r2_clrsz_1000x600', 1000, 600), ('r2_clrsz_1920x1080', 1920, 1080), ('r2_clrsz_3840x2160', 3840, 2160)])
def test_q17_2_captured_non_pow2_tag_planes_follow_the_padded_square_grid_not_the_unpadded_product(scene, w, h):
    """Q17 item 2 (H; the answer suggests the product of the true grid, 63x38 ... units): the captured tag plane (after the pass) marks exactly the units that fbc.Layout.meta_index gives on the grid padded
    to powers of two per axis (64x64, 128x128, 256x256 units: size 0x8000 / 0x20000 / 0x80000, the pre-fill covers the whole padded plane); the unpadded product (19152 / 65280 / 259200 bytes) would not
    reach the units the capture marks.  The answer's contradiction is kept: the corpus decides.  What stays U: a grid whose two PADDED dimensions differ (256x64 ...): no capture"""
    import fbc
    import scenecache
    s = scenecache.load(os.path.join(scenecache.ROOTS['3'], scene))
    rt = [x for x in s.allocs if x.role == 'RT0'][0]
    L = fbc.Layout(w, h, 4)
    assert (L.mw, L.mh) == (L.mh, L.mw) and L.mw == {1000: 64, 1920: 128, 3840: 256}[w]
    pre = s.read(rt.gpu + L.data, L.meta)
    post = s.read_after(rt.gpu + L.data, L.meta)
    assert set(pre) == {0x7f}                                             # the driver's raw pre-fill covers the whole padded plane
    marked = {i for i, b in enumerate(post) if b == 3}
    want = set()
    for ty in range(L.nty):
        for tx in range(L.ntx):
            o = L.meta_index(tx, ty) * 8
            want.update(range(o, o + 8))
    assert marked == want
    unpadded = (L.ntx * L.nty * 8 + 127) // 128 * 128
    assert unpadded < L.meta and max(marked) >= unpadded                  # units beyond the unpadded product are marked: the unpadded rule cannot hold


@needs_data
def test_q17_4_the_scissor_entry_word_is_not_listed_as_a_pointer():
    """Q17 item 4 (P/H, hardware fact): the 256x256 scissor entry 0 {0x100, 0, 0x100, 0} reads like 2^40 + 0x100 but is four u16; no consumer reads it as an address, so no container lists a relocation site in
    the scissor array (relocating it would be the identity either way)"""
    from tools.agxgen import blobstore, sz
    r = sz.make(sz.SPECS['gen_sz_256x256_scis48'], blobstore.Store().load())
    assert not [s for s in r.pi.sites if 'SCISSOR' in str(s.where).upper()]
    e0 = [o for p, o in __import__('tools.agxgen.build', fromlist=['x']).iter_objects(r.built.pass_) if 'ScissorEntry' in str(p) and 'entry 0' in str(p)]
    assert e0 and (e0[0].max_x, e0[0].max_y) == (0x100, 0x100)


@needs_data
def test_q20_b_later_launch_items_equal_the_first_launch_items_of_the_same_pipeline():
    """Q20 item B (H; the answer asks to compare the records of r2_t_2pso_vs launch 1 with r2_t_vs2 after masking pointers).  Census over the 5 later launches of the corpus that have a first-launch
    counterpart (same instance key but later_launch): ESL blocks, code records and constants are identical after masking the pointer words in 4 of 5; the fifth (r2_t_2pso_vs launch 1) differs in the pointer
    encoding (ESL bytes 0x27 / 0x28 carry the shifted code address) and in the 30 padding bytes after the end of the code of the vertex record, which hold a fragment of the earlier launch's record (stale
    bytes of the compile buffer: the same bytes occur inside the vertex record of launch 0 of the scene).  No code byte differs.  Evidence only: the instance key keeps later_launch (the corpus has no later launch of a blended /
    textured / depth pipeline)"""
    import json
    from tools.agxgen import blobstore, compose
    st = blobstore.Store().load()
    first = {}
    later = []
    for n in sorted(st.scenes):
        sd = blobstore._scene_json(n)
        if sd is None or not sd.get('draws'):
            continue
        try:
            ks = blobstore.instance_keys(sd)
        except Exception:
            continue
        if len(ks) != len(st.scenes[n]['pipelines']):
            continue
        for j, k in enumerate(ks):
            kd = json.loads(k)
            if kd['later_launch']:
                kd['later_launch'] = False
                later.append((n, j, json.dumps(kd, sort_keys=True)))
            else:
                first.setdefault(k, []).append((n, j))
    def masked(it):
        b = bytearray(it.payload)
        for s in it.sites or []:
            for i in range(8):
                b[s.offset + i] = 0
        return bytes(b)
    pairs = [(n, j, first[k][0]) for n, j, k in later if k in first]
    assert sorted((n, j) for n, j, c in pairs) == [('r2_t_2pso_aba', 1), ('r2_t_2pso_aba', 2), ('r2_t_2pso_fs', 1), ('r2_t_2pso_same', 1), ('r2_t_2pso_vs', 1)]
    exact = 0
    for n, j, (m, l) in pairs:
        A, B = st.bundle(n), st.bundle(m)
        ga, gb = compose.group_parts(A.pipelines[j]), compose.group_parts(B.pipelines[l])
        diffs = {}
        for part in ga:
            xa, xb = masked(A.items[ga[part]]), masked(B.items[gb[part]])
            d = [i for i in range(len(xa)) if xa[i] != xb[i]]
            if d:
                diffs[part] = (d, xb)
        if not diffs:
            exact += 1
            continue
        assert n == 'r2_t_2pso_vs' and set(diffs) == {'vs_esl', 'vs_code'}
        assert diffs['vs_esl'][0] == [0x28]                                             # the pointer's shifted encoding spills one byte past the 8 masked bytes
        assert all(i >= 0xe2 for i in diffs['vs_code'][0]) and all(diffs['vs_code'][1][i] == 0 for i in diffs['vs_code'][0])   # padding after the code end
        launch0 = bytes(A.items[compose.group_parts(A.pipelines[0])['vs_code']].payload)
        stale = bytes(A.items[ga['vs_code']].payload)[0xe2:].rstrip(b'\0')
        assert len(stale) >= 20 and stale in launch0                                     # a fragment of the earlier launch's record (stale bytes of the compile buffer)
    assert exact == 4

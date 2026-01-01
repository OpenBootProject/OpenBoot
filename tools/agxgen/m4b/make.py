#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generator of the M4b combination descriptions (m4b/combos/*.json).  Deterministic; `python3 -m tools.agxgen.m4b.make` rewrites the files (a test checks they are unchanged).

M4 round 1 (m4/make.py) changed FREE properties of ONE captured scene.  Round 2 uses what M3f made possible: the context donor (compose.select_context) no longer needs the description's draw
count / primitive, so a pass may have more draws than any capture of its pipelines, and a pipeline launch may be JOINED from another scene (compose.py).  Spec fields:

  base     the captured scene whose description is the start (its pipelines, targets, resources stay as captured unless `fn` changes them)
  ctx      None = the context donor compose picks (the scene with the description's key); a scene name = the context donor named by hand (compose.check_context: pass key, regime family,
           launch count, layers equal; the pipelines may differ)
  join     {launch index: scene}: the launch's items come from that scene
  nearest  the captured scene whose build the footprint check compares with (check (a) of checks.py): the context donor's own scene
  props    the property groups the combination changes against `nearest` (footprint.py), 'pipeline' = a launch's pipeline differs from the nearest's
"""
import copy
import json
import os
import sys

from tools.agxgen.m4 import make as M4
from tools.agxgen.m4.make import (RED, GREEN, BLUE, YELLOW, CYAN, MAGENTA, WHITE, T, V, ds, set_ds, set_vertices, raster, draws, size, clear_color, face, load)

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, 'combos')


class Spec(object):
    def __init__(self, name, cat, base, why, interplay, props, fn, ctx=None, join=None, nearest=None, allow=(), refuse=None, depth_free=False):
        self.name, self.cat, self.base, self.why, self.interplay, self.props, self.fn = name, cat, base, why, tuple(interplay), tuple(props), fn
        self.ctx, self.join, self.nearest, self.allow, self.refuse, self.depth_free = ctx, dict(join or {}), nearest or ctx or base, tuple(allow), refuse, depth_free


SPECS = {}


def spec(name, cat, base, why, interplay, props, ctx=None, join=None, nearest=None, allow=(), depth_free=False):
    def deco(fn):
        SPECS[name] = Spec(name, cat, base, why, interplay, props, fn, ctx, join, nearest, allow, None, depth_free)
        return fn
    return deco


# zls size / tag words of the user block at a depth target other than 64x64: rule formats.zls_layout, checked against the captured clear passes r2_clrsz_dcs_1920x1080 and r2_geo_partial (4096x4096); no captured DRAW pass
# with a depth target of another size exists
ZLS_SIZE = ('submit.user.depth_copy_tag_va', 'submit.user.depth_load_tag_va', 'submit.user.depth_store_tag_va', 'submit.user.zls_height_m1', 'submit.user.zls_width_m1')


# category: '1' = no join, footprints of captured one-property pairs where they exist; '2' = one launch joined from another capture; '3' = several launches / a hand-named context donor
def M4_ROUND1(name, base, nearest=None, extra=(), ctx=None, join=None, depth_free=False, interplay=()):
    """a round-1 tier C description that the join made buildable (m4/make.py): the description is the round-1 one, nothing is changed"""
    c = M4.COMBOS[name]
    SPECS[name] = Spec(name, '1', base, c.new, interplay, tuple(c.props) + ('vertex_data',) + tuple(extra), lambda d, _n=name: M4.COMBOS[_n].build(d), ctx, join, nearest or ctx or base, (), None, depth_free)


M4_ROUND1('c07_depth_cmp3', 'r_dep_d32')
M4_ROUND1('c08_bias_equal3', 'r_dep_d32', 'r_depth_bias', extra=('ds.depth_compare',))
M4_ROUND1('c13_strip_depth', 'r_tstrip', 'r_dep_d32')
# ---------------------------------------------------------------- three-draw / extra-draw passes on proven pipelines (draw count and primitive are free properties since M3f)
A_ = ((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7))
B_ = ((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8))
C_ = ((-0.6, -0.3), (0.7, -0.3), (0.0, 0.9))


@spec('g01_depth_write_toggle', '1', 'r_dep_d32',
      'depth pass with three draws: less + write, less_equal WITHOUT depth write, less + write; the write-less draw leaves the depth it found, so the third triangle passes over it where a written depth would have hidden it',
      ('depth write off between two depth-writing draws (no captured depth pass has three draws or a write-less draw)', 'depth less_equal with equal z against a value written by an earlier draw in the same pass'),
      ('ds.depth_compare', 'vertex_data', 'draw.counts'))
def g01(d):
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('less_equal', False), 'ds2': ds('less', True)})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.3) + T(*C_, BLUE, 0.4))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g02_depth128_three_draws_vp_scissor', '1', 'r_dep_d32',
      'depth pass at 128x128 (a size proven in batch sz only for a one-triangle clear + draw pass) with three draws (less, greater, less_equal), depth range 0.1..0.9, an off-centre viewport and an unaligned scissor (30,12,60,86)',
      ('target size 128x128 with a depth32f attachment and several draws', 'depth range remap with greater / less_equal against values written by earlier draws', 'viewport + scissor + three draws'),
      ('target.size', 'raster.viewport', 'raster.depth_range', 'raster.scissor', 'ds.depth_compare', 'vertex_data', 'draw.counts'), allow=ZLS_SIZE)
def g02(d):
    size(d, 128, 128)
    raster(d, viewport=(16, 8, 96, 100, 0.1, 0.9), scissor=(30, 12, 60, 86))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater', True), 'ds2': ds('less_equal', True)})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.7) + T(*C_, BLUE, 0.6))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g03_strip_depth_two_draws_cull', '1', 'r_tstrip',
      'triangle strips on a depth32f pass: two strip draws (less, then greater_equal) with back culling and ccw front, a viewport and a scissor; the second strip crosses the first in depth',
      ('strip + depth test + two draws', 'back cull with the winding alternation of a strip on a depth pass'),
      ('target.depth', 'ds.depth_compare', 'raster.cull', 'raster.viewport', 'raster.scissor', 'vertex_data', 'draw.counts'), ctx='r_dep_d32', nearest='r_dep_d32')
def g03(d):
    M4._add_depth(d)
    raster(d, viewport=(2, 4, 60, 56, 0.0, 1.0), scissor=(6, 6, 52, 50), cull='back', front_face='ccw')
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater_equal', True)})
    # strip 1 (z 0.3): (-.8,-.8) (0,-.8) (-.8,.8) (0,.8) (.8,-.8): triangles (v0 v1 v2) ccw, (v1 v3 v2) ccw [odd triangle flipped], (v2 v3 v4) cw = back: culled
    s1 = V(-0.8, -0.8, 0.3, RED) + V(0.0, -0.8, 0.3, RED) + V(-0.8, 0.8, 0.3, RED) + V(0.0, 0.8, 0.3, RED) + V(0.8, -0.8, 0.3, RED)
    # strip 2 (z 0.6): a ccw quad across the first (greater_equal passes only where strip 1 wrote its smaller depth)
    s2 = V(-0.9, -0.2, 0.6, GREEN) + V(0.9, -0.2, 0.6, GREEN) + V(-0.9, 0.5, 0.6, GREEN) + V(0.9, 0.5, 0.6, GREEN)
    set_vertices(d, s1 + s2)
    draws(d, [{'ds': 'ds0', 'primitive': 'triangle_strip', 'first_vertex': 0, 'vertex_count': 5}, {'ds': 'ds1', 'primitive': 'triangle_strip', 'first_vertex': 5, 'vertex_count': 4}])
    return d


@spec('g04_d32s8_depth_fail_stencil_chain', '1', 'r3_st_repl_store',
      'depth32f_stencil8 pass with three draws: replace; depth test less with depth-fail op increment_clamp; stencil test equal 2 with increment_wrap: the stencil written by one draw (incl. its depth-fail op) decides the third',
      ('depth_fail_op increment_clamp (no captured pass has a depth-fail op other than keep)', 'stencil value written by an earlier draw read by a later draw (compare equal, ref 2) on a depth + stencil pass', 'three draws on d32s8'),
      ('ds.depth_compare', 'ds.stencil', 'draw.stencil_ref', 'vertex_data', 'draw.counts'))
def g04(d):
    set_ds(d, {'ds_default': ds(),
               'ds0': ds('less', True, front={'pass_op': 'replace'}),
               'ds1': ds('less', True, front={'depth_fail_op': 'increment_clamp'}),
               'ds2': ds('less', True, front={'compare': 'equal', 'pass_op': 'increment_wrap'})})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.7) + T(*C_, BLUE, 0.3))
    draws(d, [{'ds': 'ds0', 'stencil_ref': 1, 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'stencil_ref': 1, 'first_vertex': 3, 'vertex_count': 3},
              {'ds': 'ds2', 'stencil_ref': 2, 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g05_ms4_depth_three_draws', '1', 'r3_ms4_depth',
      'MSAA 4x with a depth32f attachment (since m3d the only multisampled depth pass) and THREE draws: less, greater, equal',
      ('4x multisampled depth with three draws', 'depth equal against a per-sample value written by an earlier draw'),
      ('ds.depth_compare', 'vertex_data', 'draw.counts'))
def g05(d):
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater', True), 'ds2': ds('equal', True)})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.7) + T(*C_, BLUE, 0.5))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g06_blend_strips_two_draws', '1', 'r_bl_alpha',
      'alpha blending (the captured blend scenes have one triangle draw) of two triangle-strip draws that overlap: blend over the result of the previous draw across a draw boundary, strips with a flipped winding',
      ('blend + triangle strip', 'blend + two draws (the second blends over the first)'),
      ('draw.counts', 'vertex_data'), nearest='r_bl_alpha')
def g06(d):
    clear_color(d, (0.4, 0.2, 0.6, 1.0))
    s1 = V(-0.8, -0.7, 0.5, (1.0, 0.0, 0.0, 0.4)) + V(-0.8, 0.7, 0.5, (1.0, 0.0, 0.0, 0.4)) + V(0.2, -0.7, 0.5, (1.0, 0.0, 0.0, 0.4)) + V(0.2, 0.7, 0.5, (1.0, 0.0, 0.0, 0.4))
    s2 = V(-0.2, -0.5, 0.5, (0.0, 1.0, 0.0, 0.4)) + V(-0.2, 0.9, 0.5, (0.0, 1.0, 0.0, 0.4)) + V(0.8, -0.5, 0.5, (0.0, 1.0, 0.0, 0.4)) + V(0.8, 0.9, 0.5, (0.0, 1.0, 0.0, 0.4))
    set_vertices(d, s1 + s2)
    draws(d, [{'primitive': 'triangle_strip', 'first_vertex': 0, 'vertex_count': 4}, {'primitive': 'triangle_strip', 'first_vertex': 4, 'vertex_count': 4}])
    return d


@spec('g07_mrt4_two_draws', '1', 'r_mrt4',
      'four colour targets (fs_mrt) with two draws that overlap, a scissor and a new clear colour: each draw writes all four targets, the second over the first',
      ('MRT4 + two draws', 'MRT4 + scissor'), ('draw.counts', 'vertex_data', 'raster.scissor', 'target.clear_color'))
def g07(d):
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    raster(d, scissor=(12, 10, 40, 40))
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.5))
    draws(d, [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}])
    return d


@spec('g08_depth16_three_draws', '1', 'r_dep_d16',
      'depth16 attachment with three draws (less, greater, less_equal) and an off-centre viewport',
      ('depth16 with three draws', 'D16 compare less_equal / greater against D16-rounded values written by earlier draws'),
      ('ds.depth_compare', 'raster.viewport', 'vertex_data', 'draw.counts'))
def g08(d):
    raster(d, viewport=(4, 2, 56, 60, 0.0, 1.0))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater', True), 'ds2': ds('less_equal', True)})
    set_vertices(d, T(*A_, RED, 0.25) + T(*B_, GREEN, 0.75) + T(*C_, BLUE, 0.55))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g09_depthonly_96x80_three_draws', '1', 'r3_d32_only',
      'depth-only pass (no colour attachment) at 96x80 with three draws (less, greater, not_equal) and a depth range',
      ('depth-only + three draws', 'depth-only at a size other than 64x64'), ('target.size', 'raster.depth_range', 'ds.depth_compare', 'vertex_data', 'draw.counts'), allow=ZLS_SIZE)
def g09(d):
    size(d, 96, 80)
    raster(d, viewport=(0, 0, 96, 80, 0.25, 0.75))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater', True), 'ds2': ds('not_equal', True)})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.7) + T(*C_, BLUE, 0.4))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@spec('g10_s8_three_draws_invert_dec_replace', '1', 'r3_st_s8_store',
      'stencil8-only pass with three draws: invert, decrement_wrap with write mask 0x0f, replace with ref 0x2c and write mask 0xf0, on a stencil cleared to 0x01',
      ('stencil8 + three draws', 'invert / decrement_wrap with write masks combined on one byte'), ('ds.stencil', 'draw.stencil_ref', 'target.clear_stencil', 'vertex_data', 'draw.counts'))
def g10(d):
    d['targets']['stencil']['clear'] = 0x01
    set_ds(d, {'ds_default': ds(), 'ds0': ds('always', False, front={'pass_op': 'invert'}),
               'ds1': ds('always', False, front={'pass_op': 'decrement_wrap', 'write_mask': 0x0f}),
               'ds2': ds('always', False, front={'pass_op': 'replace', 'write_mask': 0xf0})})
    set_vertices(d, T(*A_, RED, 0.5) + T(*B_, GREEN, 0.5) + T(*C_, BLUE, 0.5))
    draws(d, [{'ds': 'ds0', 'stencil_ref': 0, 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'stencil_ref': 0, 'first_vertex': 3, 'vertex_count': 3},
              {'ds': 'ds2', 'stencil_ref': 0x2c, 'first_vertex': 6, 'vertex_count': 3}])
    return d


# ---------------------------------------------------------------- several pipeline launches in one pass (flat vertex-less shaders: the only later-launch instances captured)
def two_launch(ctx, launches, draws_spec):
    """description of a pass with len(launches) pipeline launches, from the 2/3-launch captured scene `ctx` (targets, raster, draws as captured); launches = [(scene, launch index)] give each launch's
    pipeline entry and shaders; draws_spec = [dict of overrides of the draw of the same position]"""
    base = load(ctx)
    d = copy.deepcopy(base)
    pipes = []
    for k, (sc, j) in enumerate(launches):
        s = load(sc)
        for kk, v in s['shaders'].items():
            if kk in d['shaders'] and d['shaders'][kk]['source'] != v['source']:
                raise ValueError('shader %s differs between %s and %s' % (kk, ctx, sc))
            d['shaders'].setdefault(kk, v)
        used = []
        for x in s['draws']:
            if not used or x['pipeline'] != used[-1]:
                used.append(x['pipeline'])
        p = copy.deepcopy([q for q in s['pipelines'] if q['name'] == used[j]][0])
        p['name'] = 'pso%d' % k
        pipes.append(p)
    d['pipelines'] = pipes
    keep = set(p['vs'] for p in pipes) | set(p['fs'] for p in pipes) | {None}
    d['shaders'] = {k: v for k, v in d['shaders'].items() if k in keep}
    tmpl = copy.deepcopy(base['draws'][0])
    out = []
    for i, s in enumerate(draws_spec):
        x = copy.deepcopy(tmpl)
        x['pipeline'] = 'pso%d' % i
        x.update(s)
        out.append(x)
    d['draws'] = out
    return d


# vs_min vertices 0..5: (-.8,-.8) (.8,-.8) (0,.8) | (-.8,.1) (.8,.1) (0,.9); vs_min2 draws only the first triangle (vertices 0..2)
def L(scene, j=0):
    return (scene, j)


FIRST = {'A': 'r2_t0', 'B': 'r2_t_fs2', 'P': 'r2_t_fspos', 'V': 'r2_t_vs2', 'M': 'r2_t_wmask0'}                  # first-launch pipelines (vs, fs): A min/min, B min/min2, P min/pos, V min2/min, M min/min with write mask none
LATE = {'A': ('r2_t_2pso_same', 1), 'B': ('r2_t_2pso_fs', 1), 'V': ('r2_t_2pso_vs', 1), 'Q': ('r2_t_2pso_both', 1)}     # later launches: A min/min, B min/min2, V min2/min, Q min2/pos


def _two(name, why, interplay, first, late, dspec, props=(), ctx='r2_t_2pso_both', post=None):
    join = {0: FIRST[first], 1: LATE[late][0]}
    nearest = ctx

    def fn(d, _f=first, _l=late, _c=ctx, _s=dspec, _p=post):
        d = two_launch(_c, [(FIRST[_f], 0), LATE[_l]], _s)
        if _p:
            d = _p(d)
        return d
    SPECS[name] = Spec(name, '3', ctx, why, interplay, ('pipeline', 'draw.counts') + tuple(props), fn, ctx, join, nearest)


_two('h01_fspos_then_fs2', 'two pipelines in one pass: the position-reading fragment program fs_pos (vs_min) draws the large triangle, then the constant-colour fs_min2 pipeline draws a second triangle over it',
     ('fragment programs fs_pos then fs_min2 in one pass (pipeline switch between different fragment programs, captured only as 2pso_fs (min then min2) and 2pso_both)', 'a launch joined from the single-draw capture r2_t_fspos'),
     'P', 'B', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}], ctx='r2_t_2pso_fs')


_two('h02_wmask_none_then_fs2', 'a pipeline with colour write mask NONE draws the large triangle (writes nothing), then a different pipeline (fs_min2) draws the second triangle: the masked draw leaves no trace, only the second triangle is visible',
     ('write-mask-none pipeline followed by a normal pipeline in one pass (the captured write-mask-none pass r2_t_wmask0 has one launch)', 'a launch joined from r2_t_wmask0'),
     'M', 'B', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}], ctx='r2_t_2pso_fs')

_two('h03_fs2_then_fspos_vs2_vp_scissor', 'the constant-colour pipeline fs_min2 (vs_min) draws the second triangle, then the pipeline vs_min2 + fs_pos draws the first over it, with an off-centre viewport (6,10,40,36) and a non-tile-aligned scissor (5,9,37,29): fs_pos shades by framebuffer position, not viewport position',
     ('fs_pos under an off-centre viewport + scissor (no capture combines fragment-position shading with a viewport)', 'a joined single-draw launch (r2_t_fs2) in front of the captured vs_min2 + fs_pos launch', 'pipeline switch under viewport + scissor'),
     'B', 'Q', [{'first_vertex': 3, 'vertex_count': 3}, {'first_vertex': 0, 'vertex_count': 3}], props=('raster.viewport', 'raster.scissor'), ctx='r2_t_2pso_both',
     post=lambda d: (raster(d, viewport=(6, 10, 40, 36, 0.0, 1.0), scissor=(5, 9, 37, 29)), d)[1])

_two('h04_vs2_then_fs2_scissor32', 'vs_min2 + fs_min (joined from r2_t_vs2) draws the first triangle, then vs_min + fs_min2 (the captured later launch) draws the second triangle with a tile-aligned scissor (16,16,32,32)',
     ('a vertex-program change (vs_min2 -> vs_min) and a fragment-program change in one pass', 'tile-aligned scissor over a pipeline switch'),
     'V', 'B', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}], props=('raster.scissor',), ctx='r2_t_2pso_fs',
     post=lambda d: (raster(d, scissor=(16, 16, 32, 32)), d)[1])

_two('h08_fspos_then_min_two_joins', 'fs_pos (joined from r2_t_fspos) draws the first triangle, then fs_min (joined from the later launch of r2_t_2pso_same) draws the second over it: BOTH launches are joined, the context donor r2_t_2pso_vs has neither',
     ('two joined launches in one pass (single-draw capture r2_t_fspos and the later launch of r2_t_2pso_same) in a context donor with other pipelines',),
     'P', 'A', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}], ctx='r2_t_2pso_vs')

_two('h06_fspos_then_fs2_128', 'h01 at 128x128 (fs_pos divides the pixel position by the constant 64: from x = 64 on the red / green channels saturate)',
     ('pipeline switch at 128x128 (batch sz proved the size rules for one launch only)', 'fs_pos saturation beyond the 64x64 gradient'),
     'P', 'B', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 3, 'vertex_count': 3}], props=('target.size',), ctx='r2_t_2pso_fs',
     post=lambda d: (size(d, 128, 128), d)[1])

_two('h07_wmask_none_then_pos_192', 'write-mask-none pipeline draws the first triangle (nothing), then vs_min2 + fs_pos draws the same triangle at 192x192: the position gradient shows where the masked draw would have been',
     ('write-mask-none launch + fs_pos launch at a size from batch sz (192x192)',), 'M', 'Q', [{'first_vertex': 0, 'vertex_count': 3}, {'first_vertex': 0, 'vertex_count': 3}], props=('target.size',), ctx='r2_t_2pso_both',
     post=lambda d: (size(d, 192, 192), d)[1])


@spec('h05_three_launches_a_b_a_scissor_vp', '1', 'r2_t_2pso_aba',
      'the captured three-launch pass A, B, A (fs_min, fs_min2, fs_min) with three overlapping vertex windows of vs_min (0, 3, 1) under an off-centre viewport (8,6,48,50) and a non-aligned scissor (7,9,41,37)',
      ('three launches (the third reuses the first launch\'s code record) with a viewport and a scissor', 'overlap order of three launches, the third a window (vertices 1..3) no capture draws'),
      ('draw.counts', 'raster.viewport', 'raster.scissor'), ctx='r2_t_2pso_aba', nearest='r2_t_2pso_aba')
def h05(d):
    raster(d, viewport=(8, 6, 48, 50, 0.0, 1.0), scissor=(7, 9, 41, 37))
    for x, (fv, vc) in zip(d['draws'], ((0, 3), (3, 3), (1, 3))):
        x['first_vertex'], x['vertex_count'] = fv, vc
    return d


# ---------------------------------------------------------------- tier C row c01 made buildable by the depth-free pipeline join
@spec('c01_depth_blend_2draw', '2', 'r_dep_d32',
      'depth test less + alpha blend (alpha 0.4: the round-1 alpha 0.5 sits on a rounding tie) + two overlapping triangles in two draws; the blend pipeline instance (vs_main + fs_vary + alpha blend, no depth format) is joined from r_bl_alpha into the depth pass of r_dep_d32',
      ('alpha blending together with a depth32f attachment and depth test (blend + depth: no capture; the blend pipeline is joined from a scene without depth format)', 'blend over the first draw where the second passes the depth test, no blend where it fails'),
      ('pipeline', 'draw.counts', 'vertex_data'), ctx='r_dep_d32', join={0: 'r_bl_alpha'}, nearest='r_dep_d32', depth_free=True)
def c01(d):
    M4.c01(d)
    set_vertices(d, T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), (0.0, 1.0, 0.0, 0.4), 0.3) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), (1.0, 0.0, 0.0, 0.4), 0.7))
    return d




# ---------------------------------------------------------------- description files
def description(name):
    sp = SPECS[name]
    d = sp.fn(load(sp.base))
    return finish(sp, d)


def finish(sp, d):
    base_pv = load(sp.base)['provenance']
    d['name'] = sp.name
    d['provenance'] = {'source_file': 'tools/agxgen/m4b/make.py', 'source_line': 0, 'table': 'agxgen M4b combination, base scene %s' % sp.base, 'run_function': base_pv.get('run_function'),
                       'why': sp.why, 'gate': None, 'table_row': {}, 'captured_pass': 'none: no capture has this combination; the description has never been run on a GPU', 'notes': list(sp.interplay)}
    d['notes'] = ['M4b combination %s: %s' % (sp.name, sp.why), 'base captured scene: %s; context donor: %s; joins: %s' % (sp.base, sp.ctx or 'by key', sp.join or 'none')]
    return d


def dumps(d):
    return json.dumps(d, indent=1, sort_keys=False) + '\n'


def main(argv=None):
    os.makedirs(OUT, exist_ok=True)
    for name in SPECS:
        with open(os.path.join(OUT, name + '.json'), 'w') as f:
            f.write(dumps(description(name)))
    print('%d descriptions written to %s' % (len(SPECS), OUT))
    return 0


if __name__ == '__main__':
    sys.exit(main())

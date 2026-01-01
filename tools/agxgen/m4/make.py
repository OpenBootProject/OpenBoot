#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generator of the M4 combination descriptions (m4/combos/*.json).  Deterministic; `python3 -m tools.agxgen.m4.make` rewrites the files (a test checks they are unchanged).

Every combination starts from the description of ONE captured scene (`base`, deep copy: pipelines, targets, shaders stay as captured so that the blob-store key of the base is kept)
and changes properties the reach experiments (reach.py) measured as free; tier B changes free properties of a pipeline with a bound property (blend, MSAA, MRT, texture, other
formats); tier C descriptions combine bound properties no captured key has (not buildable: m4-missing-blobs.tsv).

COMBOS[name] = Combo(tier, base, new, props, build).  `props` = the property groups the combination changes against its base (check (a) of check.py: only the fields of these may
differ between the build of the combination and the build of the base).  Vertex records are the corpus layout (vs_main / fs_vary: float4 pos, float4 colour, float2 uv, 2 pad).
"""
import copy
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
AGX = os.path.dirname(HERE)
SCENES = os.path.join(AGX, 'scenes')
OUT = os.path.join(HERE, 'combos')

FACE = {'compare': 'always', 'fail_op': 'keep', 'depth_fail_op': 'keep', 'pass_op': 'keep', 'read_mask': 255, 'write_mask': 255}


class Combo(object):
    def __init__(self, name, tier, base, new, props, build, notes=(), nearest=None, allow=()):
        self.name, self.tier, self.base, self.new, self.props, self.build, self.notes, self.nearest, self.allow = name, tier, base, new, tuple(props), build, list(notes), nearest, tuple(allow)


COMBOS = {}


def combo(name, tier, base, new, props, notes=(), nearest=None, allow=()):
    def deco(fn):
        COMBOS[name] = Combo(name, tier, base, new, props, fn, notes, nearest, allow)
        return fn
    return deco


# ---------------------------------------------------------------- helpers
def load(name):
    with open(os.path.join(SCENES, name + '.json')) as f:
        return json.load(f)


def V(x, y, z=0.5, col=(1.0, 1.0, 1.0, 1.0), uv=(0.0, 0.0)):
    return [float(x), float(y), float(z), 1.0] + [float(c) for c in col] + [float(uv[0]), float(uv[1]), 0.0, 0.0]


def T(a, b, c, col, z=0.5):
    """one triangle: three (x, y) pairs, one colour, one z"""
    return V(a[0], a[1], z, col) + V(b[0], b[1], z, col) + V(c[0], c[1], z, col)


def set_vertices(d, flat, name='vertex'):
    for b in d['resources']['buffers']:
        if b['name'] == name:
            b['size'] = 4 * len(flat)
            b['contents'] = [{'f32': list(flat)}]
            return
    raise KeyError(name)


def face(**kw):
    f = dict(FACE)
    f.update(kw)
    return f


def ds(compare='always', write=False, front=None, back=None):
    f = face(**(front or {}))
    b = face(**(back if back is not None else (front or {})))
    return {'depth_compare': compare, 'depth_write': write, 'front_stencil': f, 'back_stencil': b}


def set_ds(d, states):
    d['depth_stencil_states'] = states


def raster(d, name='rs0', **kw):
    rs = d['raster_states'][name]
    vp = kw.pop('viewport', None)
    if vp:
        rs['viewports'][0].update(dict(zip(('x', 'y', 'w', 'h', 'znear', 'zfar'), (float(v) for v in vp))))
    sc = kw.pop('scissor', None)
    if sc:
        rs['scissors'] = [dict(zip(('x', 'y', 'w', 'h'), sc))]
    rs.update(kw)
    return rs


def draws(d, spec):
    """replace the draws by copies of the first captured draw: spec = [dict of overrides ('ds' -> depth_stencil name, 'raster' -> name, any draw field)]"""
    tmpl = copy.deepcopy(d['draws'][0])
    out = []
    for s in spec:
        x = copy.deepcopy(tmpl)
        s = dict(s)
        if 'ds' in s:
            x['depth_stencil'] = s.pop('ds')
        x.update(s)
        out.append(x)
    d['draws'] = out


def clear_color(d, rgba):
    for c in d['targets']['color']:
        c['clear'] = list(rgba)


def size(d, w, h):
    t = d['targets']
    t['width'], t['height'] = w, h
    for c in t['color']:
        c['width'], c['height'] = w, h
        c['texture']['width'], c['texture']['height'] = w, h
        if c.get('resolve'):
            c['resolve']['width'], c['resolve']['height'] = w, h
    for k in ('depth', 'stencil'):
        if t.get(k):
            t[k]['width'], t[k]['height'] = w, h
            t[k]['texture']['width'], t[k]['texture']['height'] = w, h
    for rs in d['raster_states'].values():
        rs['viewports'][0].update(w=float(w), h=float(h))


def finish(c, d):
    d['name'] = c.name
    base_pv = d['provenance']
    d['provenance'] = {'source_file': 'tools/agxgen/m4/make.py', 'source_line': 0, 'table': 'agxgen M4 combination (tier %s), base scene %s' % (c.tier, c.base),
                       'run_function': base_pv.get('run_function'), 'why': c.new, 'gate': None, 'table_row': {},
                       'captured_pass': 'none: no capture has this combination; the description has never been run on a GPU', 'notes': list(c.notes)}
    d['notes'] = ['M4 combination %s (tier %s): %s' % (c.name, c.tier, c.new), 'base captured scene (blob-store key): %s' % c.base]
    return d


# ---------------------------------------------------------------- tier A: free properties of proven pipelines
RED, GREEN, BLUE, YELLOW, CYAN, MAGENTA, WHITE = (1.0, 0.0, 0.0, 1.0), (0.0, 1.0, 0.0, 1.0), (0.0, 0.0, 1.0, 1.0), (1.0, 1.0, 0.0, 1.0), (0.0, 1.0, 1.0, 1.0), (1.0, 0.0, 1.0, 1.0), (1.0, 1.0, 1.0, 1.0)


@combo('a01_depth_zrange_cull_scissor', 'A', 'r_dep_d32',
       'depth pass with an off-centre viewport (6,10,40,36) with depth range 0.25..0.75, a non-tile-aligned scissor (5,9,37,29) and back culling with ccw front, in one pass, two draws',
       ('raster.cull', 'raster.viewport', 'raster.scissor', 'raster.depth_range', 'vertex_data', 'draw.counts'))
def a01(d):
    raster(d, viewport=(6, 10, 40, 36, 0.25, 0.75), scissor=(5, 9, 37, 29), cull='back', front_face='ccw')
    vb = T((-0.9, -0.9), (0.9, -0.9), (0.0, 0.9), GREEN, 0.2)                                        # A, ccw = front, z 0.2
    vb += T((-0.5, -0.6), (0.9, -0.6), (0.3, 0.8), RED, 0.6)                                         # B1, ccw = front, z 0.6
    vb += T((-0.6, -0.2), (0.0, 0.7), (0.6, -0.2), BLUE, 0.05)                                       # B2, cw = back: culled although nearest
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 6}])
    return d


@combo('a02_bias_swapped_draws', 'A', 'r_depth_bias',
       'the captured depth-bias pass with the bias moved from the second draw to the FIRST draw (same vertex data, same states otherwise): depth-bias array entry 0 carries the bias, the second draw returns to the unbiased state',
       ('raster.depth_bias',), allow=('DepthBiasEntry array entry 1.constant',))
def a02(d):
    rs0, rs1 = d['raster_states']['rs0'], d['raster_states']['rs1']
    d['raster_states'] = {'rs0': rs1, 'rs1': rs0}                # rs0 now has the bias, rs1 none; draws keep rs0 / rs1
    return d


@combo('a03_depth_ge_ne_clear0', 'A', 'r_dep_d32',
       'depth compare greater_equal then not_equal (never captured) on a depth buffer cleared to 0.0 (clear depth 0.0 never captured)',
       ('ds.depth_compare', 'target.clear_depth', 'vertex_data', 'draw.counts'))
def a03(d):
    d['targets']['depth']['clear'] = 0.0
    set_ds(d, {'ds_default': ds(), 'ds0': ds('greater_equal', True), 'ds1': ds('not_equal', True)})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.3) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.3)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a04_depth_never_lequal', 'A', 'r_dep_d32',
       'depth compare never (a draw that draws nothing and writes nothing) followed by less_equal on a triangle whose z equals the depth clear value 0.5 exactly (equality passes)',
       ('ds.depth_compare', 'target.clear_depth', 'vertex_data', 'draw.counts'))
def a04(d):
    d['targets']['depth']['clear'] = 0.5
    set_ds(d, {'ds_default': ds(), 'ds0': ds('never', True), 'ds1': ds('less_equal', True)})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.1) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.5)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a05_stencil_ref_masks', 'A', 'r3_st_repl_store',
       'stencil replace with write mask 0xf0 and ref 0x35 on a stencil cleared to 0x0a, then a stencil test equal with read mask 0xf0 / ref 0x3f and increment_wrap with write mask 0x0f (non-trivial reference and masks); depth / stencil stored',
       ('ds.stencil', 'draw.stencil_ref', 'target.clear_stencil', 'vertex_data', 'draw.counts'))
def a05(d):
    d['targets']['stencil']['clear'] = 0x0a
    set_ds(d, {'ds_default': ds(), 'ds0': ds('always', False, front={'pass_op': 'replace', 'read_mask': 255, 'write_mask': 0xf0}),
               'ds1': ds('always', False, front={'compare': 'equal', 'pass_op': 'increment_wrap', 'read_mask': 0xf0, 'write_mask': 0x0f})})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.4) + T((-0.5, -0.7), (0.8, -0.7), (0.2, 0.8), GREEN, 0.4)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'stencil_ref': 0x35, 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'stencil_ref': 0x3f, 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a06_s8_wrap_scissor', 'A', 'r3_st_s8_store',
       'stencil8-only attachment cleared to 0xfe, two draws that both increment_wrap (the overlap wraps 0xfe -> 0xff -> 0x00), with an off-centre viewport and a scissor',
       ('ds.stencil', 'target.clear_stencil', 'raster.viewport', 'raster.scissor', 'vertex_data', 'draw.counts'))
def a06(d):
    d['targets']['stencil']['clear'] = 0xfe
    raster(d, viewport=(4, 4, 56, 52, 0.0, 1.0), scissor=(10, 6, 40, 40))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('always', False, front={'pass_op': 'increment_wrap'}), 'ds1': ds('always', False, front={'pass_op': 'increment_wrap'})})
    vb = T((-0.9, -0.8), (0.3, -0.8), (-0.3, 0.8), RED, 0.5) + T((-0.3, -0.8), (0.9, -0.8), (0.3, 0.8), GREEN, 0.5)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a07_clear_values_cds', 'A', 'r3_st_inc_store',
       'colour, depth and stencil clear values never captured together (0.33, 0.66, 0.11, 0.99 / depth 0.3 / stencil 0x5a): a z 0.2 triangle passes depth less, a z 0.4 triangle is hidden by the cleared depth; stencil invert',
       ('target.clear_color', 'target.clear_depth', 'target.clear_stencil', 'ds.depth_compare', 'ds.stencil', 'vertex_data', 'draw.counts'))
def a07(d):
    clear_color(d, (0.33, 0.66, 0.11, 0.99))
    d['targets']['depth']['clear'] = 0.3
    d['targets']['stencil']['clear'] = 0x5a
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True, front={'pass_op': 'invert'}), 'ds1': ds('less', True, front={'pass_op': 'invert'})})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.2) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.4)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a08_d16_zrange_scissor', 'A', 'r_dep_d16',
       'depth16 attachment with a depth range 0.1..0.9, a scissor and an off-centre viewport (D16 quantisation of a remapped depth), two overlapping draws',
       ('raster.viewport', 'raster.depth_range', 'raster.scissor', 'vertex_data', 'draw.counts'))
def a08(d):
    raster(d, viewport=(0, 8, 64, 48, 0.1, 0.9), scissor=(8, 12, 44, 36))
    vb = T((-0.9, -0.8), (0.6, -0.8), (-0.2, 0.8), RED, 0.3) + T((-0.5, -0.6), (0.9, -0.6), (0.3, 0.9), GREEN, 0.1)    # remapped 0.34 / 0.18: not near a 16-bit rounding tie
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('a09_depthonly_zrange_cull', 'A', 'r3_d32_only',
       'depth-only pass (no colour attachment) with depth range 0.2..0.6, back culling with ccw front, a scissor and two draws; only the depth image is read back',
       ('raster.cull', 'raster.depth_range', 'raster.scissor', 'vertex_data', 'draw.counts'))
def a09(d):
    raster(d, viewport=(0, 0, 64, 64, 0.2, 0.6), scissor=(6, 6, 50, 52), cull='back', front_face='ccw')
    vb = T((-0.9, -0.9), (0.7, -0.9), (-0.1, 0.8), RED, 0.5) + T((-0.7, -0.5), (0.9, -0.5), (0.2, 0.9), GREEN, 0.25)
    vb += T((-0.8, 0.0), (0.0, 0.9), (0.5, 0.0), BLUE, 0.0)                                         # cw = back, culled
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 6}])
    return d


@combo('a10_many_tris_depth', 'A', 'r_dep_d32',
       '66 primitives in two draws (33 + 33) with depth less on a depth pass (the user-block flag byte +0x247 for 63 or more primitives is only captured without depth), different z per draw',
       ('vertex_data', 'draw.counts'))
def a10(d):
    vb = []
    for k in range(33):                                                  # draw 0: a grid of 6 columns x 6 rows (33 triangles), red, z 0.6
        cx, cy = -0.83 + 0.33 * (k % 6), 0.75 - 0.33 * (k // 6)
        vb += T((cx - 0.14, cy - 0.14), (cx + 0.14, cy - 0.14), (cx, cy + 0.14), RED, 0.6)
    for k in range(33):                                                  # draw 1: the same grid shifted by (0.1, -0.08): every triangle overlaps its twin; green, z 0.3 (nearer)
        cx, cy = -0.83 + 0.33 * (k % 6) + 0.1, 0.75 - 0.33 * (k // 6) - 0.08
        vb += T((cx - 0.14, cy - 0.14), (cx + 0.14, cy - 0.14), (cx, cy + 0.14), GREEN, 0.3)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 99}, {'ds': 'ds1', 'first_vertex': 99, 'vertex_count': 99}])
    return d


@combo('a11_inst_scissor_viewport', 'A', 'r_inst',
       'four instances of one triangle (vs_inst places and tints each) with a non-tile-aligned scissor and an off-centre viewport (instancing together with scissor and viewport)',
       ('raster.viewport', 'raster.scissor', 'draw.instances', 'vertex_data'))
def a11(d):
    raster(d, viewport=(2, 6, 60, 52, 0.0, 1.0), scissor=(9, 11, 41, 37))
    draws(d, [{'instance_count': 4}])
    return d


@combo('a12_strip_cull', 'A', 'r_tstrip',
       'triangle strip of 6 vertices whose zig-zag turns back on itself (the first two triangles are clockwise, the last two counter-clockwise) with back culling and ccw front face: the strip alternation and the cull interact',
       ('raster.cull', 'vertex_data', 'draw.counts'))
def a12(d):
    raster(d, cull='back', front_face='ccw')
    pts = [(-0.9, -0.7), (-0.9, 0.0), (-0.4, -0.7), (-0.4, 0.0), (-0.7, 0.6), (-0.1, 0.8)]
    cols = [RED, GREEN, BLUE, YELLOW, CYAN, MAGENTA]
    set_vertices(d, sum((V(p[0], p[1], 0.5, c) for p, c in zip(pts, cols)), []))
    draws(d, [{'vertex_count': 6}])
    return d


@combo('a13_idx_first_base', 'A', 'r3_basevertex',
       'indexed u16 draw with a first index (byte offset 4 into the index buffer), base vertex 2 and 6 indices (two triangles of the strip-like quad) combined with a scissor and back culling',
       ('draw.index_offset', 'draw.base_vertex', 'draw.counts', 'raster.scissor', 'raster.cull', 'vertex_data'))
def a13(d):
    raster(d, scissor=(8, 8, 40, 44), cull='back', front_face='ccw')
    vb = V(0.99, 0.99, 0.5, WHITE) + V(0.98, 0.98, 0.5, WHITE) + V(-0.8, -0.8, 0.5, RED) + V(0.2, -0.8, 0.5, RED) + V(0.2, 0.7, 0.5, RED) + V(-0.8, 0.7, 0.5, RED) + V(0.9, 0.5, 0.5, CYAN)
    set_vertices(d, vb)
    for b in d['resources']['buffers']:
        if b['name'] == 'index':
            idx = [3, 3, 0, 1, 2, 0, 2, 3]
            b['size'] = 2 * len(idx)
            b['contents'] = [{'u16': idx}]
    draws(d, [{'base_vertex': 2, 'index': dict(d['draws'][0]['index'], offset=4, count=6)}])
    return d


@combo('a14_indirect_idx_first_base_inst', 'A', 'r_indirect_idx',
       'indirect indexed draw whose argument buffer says index count 6, 2 instances, first index 2, base vertex 1 (instancing, first index and base vertex through the indirect arguments), with a scissor',
       ('draw.indirect_args', 'raster.scissor', 'vertex_data'))
def a14(d):
    raster(d, scissor=(6, 10, 48, 40))
    for b in d['resources']['buffers']:
        if b['name'] == 'vertex':
            vb = V(0.99, 0.99, 0.5, WHITE) + V(-0.7, -0.7, 0.5, RED) + V(0.7, -0.7, 0.5, GREEN) + V(0.7, 0.7, 0.5, BLUE) + V(-0.7, 0.7, 0.5, YELLOW)
            b['size'] = 4 * len(vb)
            b['contents'] = [{'f32': vb}]
        if b['name'] == 'indirect-args':
            b['contents'] = [{'u32': [6, 2, 2, 1, 0]}]
        if b['name'] == 'index':
            b['size'] = 16
            b['contents'] = [{'u16': [5, 5, 0, 1, 2, 0, 2, 3]}]
    d['draws'][0]['indirect']['arguments'] = {'index_count': 6, 'instance_count': 2, 'first_index': 2, 'base_vertex': 1, 'base_instance': 0}
    return d


@combo('a15_odd_size_scissor', 'A', 'r_scissor',
       'target size 100x70 (not a multiple of the 64x64 tile, never captured with a draw) with a scissor (13,7,71,53) that is not tile aligned, a clear colour never captured, vertex data in the new extent',
       ('target.size', 'raster.scissor', 'raster.viewport', 'target.clear_color', 'vertex_data'))
def a15(d):
    size(d, 100, 70)
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    raster(d, scissor=(13, 7, 71, 53))
    set_vertices(d, T((-0.9, -0.8), (0.9, -0.8), (0.0, 0.9), RED, 0.5))
    return d


@combo('a16_wire_scissor_cull', 'A', 'r_wire',
       'wireframe fill of two triangles, one of them back-facing (culled in wireframe mode too), with a scissor (lines: H rules, all line pixels are edge class)',
       ('raster.fill', 'raster.cull', 'raster.scissor', 'vertex_data', 'draw.counts'))
def a16(d):
    raster(d, cull='back', front_face='ccw', scissor=(8, 8, 44, 40))
    set_vertices(d, T((-0.8, -0.7), (0.6, -0.7), (-0.1, 0.8), RED, 0.5) + T((0.1, -0.3), (-0.5, 0.5), (0.7, 0.6), BLUE, 0.5))
    draws(d, [{'vertex_count': 6}])
    return d


# ---------------------------------------------------------------- tier B: pipelines with a bound property (blend, MSAA, MRT, formats) and new free properties
@combo('b01_blend_alpha_overlap', 'B', 'r_bl_alpha',
       'alpha blending (src_alpha / one_minus_src_alpha) of three overlapping translucent triangles in ONE draw (primitive order inside a draw) plus a culled one, scissor, off-centre viewport and a clear colour never captured',
       ('raster.cull', 'raster.viewport', 'raster.scissor', 'target.clear_color', 'vertex_data', 'draw.counts'))
def b01(d):
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    raster(d, viewport=(4, 4, 56, 56, 0.0, 1.0), scissor=(6, 8, 50, 46), cull='back', front_face='ccw')
    vb = T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), (1.0, 0.0, 0.0, 0.4), 0.5)                  # alpha 0.4: no channel result of the blend falls on a .5 code tie
    vb += T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), (0.0, 1.0, 0.0, 0.4), 0.5)
    vb += T((-0.7, 0.0), (0.7, 0.0), (0.0, -0.8), (0.0, 0.0, 1.0, 0.4), 0.5)                       # cw: back, culled
    vb += T((-0.3, -0.7), (0.3, -0.7), (0.0, 0.5), (1.0, 1.0, 1.0, 0.2), 0.5)
    set_vertices(d, vb)
    draws(d, [{'vertex_count': 12}])
    return d


@combo('b02_blend_f16_overlap', 'B', 'r_bl_f16',
       'alpha blending into an rgba16f target with two overlapping translucent triangles in one draw, scissor, back culling and a clear colour never captured',
       ('raster.cull', 'raster.scissor', 'target.clear_color', 'vertex_data', 'draw.counts'))
def b02(d):
    clear_color(d, (0.25, 0.5, 0.125, 1.0))
    raster(d, scissor=(7, 9, 48, 44), cull='back', front_face='ccw')
    vb = T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), (1.0, 0.0, 0.0, 0.5), 0.5) + T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), (0.0, 1.0, 0.0, 0.25), 0.5)
    set_vertices(d, vb)
    draws(d, [{'vertex_count': 6}])
    return d


@combo('b03_blend_const_viewport', 'B', 'r_bl_const',
       'blend with the blend constant factor and a blend colour never captured, an off-centre viewport and a scissor, two triangles in one draw',
       ('draw.blend_constant', 'raster.viewport', 'raster.scissor', 'vertex_data', 'draw.counts'))
def b03(d):
    raster(d, viewport=(5, 7, 50, 50, 0.0, 1.0), scissor=(9, 9, 40, 40))
    d['draws'][0]['blend_constant'] = [0.25, 0.5, 0.75, 0.5]
    set_vertices(d, T((-0.9, -0.8), (0.6, -0.8), (-0.1, 0.8), (0.8, 0.5, 0.0, 1.0), 0.5) + T((-0.4, -0.5), (0.9, -0.5), (0.3, 0.9), (0.0, 0.5, 1.0, 1.0), 0.5))
    draws(d, [{'vertex_count': 6, 'blend_constant': [0.25, 0.5, 0.75, 0.5]}])
    return d


@combo('b04_msaa4_scissor_vp_cull', 'B', 'r3_ms4_sr',
       'MSAA 4x with store-and-resolve, a scissor, an off-centre viewport and back culling with ccw front, two overlapping triangles in one draw (per-sample coverage under scissor and viewport)',
       ('raster.cull', 'raster.viewport', 'raster.scissor', 'vertex_data', 'draw.counts'))
def b04(d):
    raster(d, viewport=(4, 6, 56, 52, 0.0, 1.0), scissor=(8, 10, 44, 40), cull='back', front_face='ccw')
    vb = T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), RED, 0.5) + T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), GREEN, 0.5) + T((-0.6, 0.2), (0.0, 0.8), (0.6, 0.2), BLUE, 0.5)
    set_vertices(d, vb)
    draws(d, [{'vertex_count': 9}])
    return d


@combo('b05_msaa8_overlap_clear', 'B', 'r3_ms8_sr',
       'MSAA 8x with store-and-resolve: three overlapping triangles in one draw with a clear colour never captured',
       ('target.clear_color', 'vertex_data', 'draw.counts'))
def b05(d):
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    vb = T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), RED, 0.5) + T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), GREEN, 0.5) + T((-0.2, -0.9), (0.4, 0.5), (0.9, -0.9), BLUE, 0.5)
    set_vertices(d, vb)
    draws(d, [{'vertex_count': 9}])
    return d


@combo('b06_msaa2_scissor_inst', 'B', 'r3_ms2_sr',
       'MSAA 2x with store-and-resolve, a scissor whose edges are not on the 2x2 quad grid and a different triangle (per-sample coverage cut by the scissor)',
       ('raster.scissor', 'vertex_data'))
def b06(d):
    raster(d, scissor=(7, 5, 45, 51))
    set_vertices(d, T((-0.9, -0.9), (0.8, -0.7), (-0.1, 0.9), RED, 0.5))
    return d


@combo('b07_mrt4_scissor_vp_cull', 'B', 'r_mrt4',
       'four render targets (fs_mrt: the colour and three variants of it) with a scissor, an off-centre viewport, back culling and a clear colour never captured',
       ('raster.cull', 'raster.viewport', 'raster.scissor', 'target.clear_color', 'vertex_data', 'draw.counts'))
def b07(d):
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    raster(d, viewport=(4, 4, 56, 56, 0.0, 1.0), scissor=(8, 6, 44, 46), cull='back', front_face='ccw')
    set_vertices(d, T((-0.9, -0.8), (0.6, -0.8), (-0.1, 0.8), RED, 0.5) + T((0.0, -0.5), (-0.5, 0.5), (0.9, 0.6), BLUE, 0.5) + T((-0.4, -0.5), (0.8, -0.5), (0.3, 0.9), GREEN, 0.5))
    draws(d, [{'vertex_count': 9}])
    return d


@combo('b08_bgra8_scissor_cull_clear', 'B', 'r_fmt_bgra8',
       'bgra8 target (swizzled storage) with a scissor, back culling, a viewport and a clear colour never captured; a second, culled triangle in the same draw',
       ('raster.cull', 'raster.viewport', 'raster.scissor', 'target.clear_color', 'vertex_data', 'draw.counts'))
def b08(d):
    clear_color(d, (0.33, 0.66, 0.11, 1.0))
    raster(d, viewport=(3, 5, 58, 54, 0.0, 1.0), scissor=(9, 9, 43, 41), cull='back', front_face='ccw')
    set_vertices(d, T((-0.9, -0.8), (0.7, -0.8), (-0.1, 0.8), (1.0, 0.25, 0.0, 1.0), 0.5) + T((0.0, 0.1), (-0.6, 0.7), (0.7, 0.7), BLUE, 0.5))
    draws(d, [{'vertex_count': 6}])
    return d


@combo('b09_rgb10a2_scissor_clear', 'B', 'r_fmt_rgb10a2',
       'rgb10a2 target with a scissor, a viewport and a clear colour never captured (no 10-bit code of it is near a .5 rounding tie); two overlapping triangles in one draw (10-bit rounding of interpolated colours)',
       ('raster.viewport', 'raster.scissor', 'target.clear_color', 'vertex_data', 'draw.counts'))
def b09(d):
    clear_color(d, (0.33, 0.66, 0.12, 1.0))
    raster(d, viewport=(3, 5, 58, 54, 0.0, 1.0), scissor=(9, 9, 43, 41))
    set_vertices(d, T((-0.9, -0.8), (0.7, -0.8), (-0.1, 0.8), (0.3, 0.6, 0.9, 1.0), 0.5) + T((-0.3, -0.6), (0.9, -0.2), (0.4, 0.9), (0.9, 0.1, 0.2, 1.0), 0.5))
    draws(d, [{'vertex_count': 6}])
    return d


@combo('b10_srgb_scissor_cull', 'B', 'r_fmt_srgb8',
       'sRGB8 target with back culling and a scissor (the captured clear colour: the sRGB encoder of a new clear value could sit on a rounding tie); two triangles in one draw',
       ('raster.cull', 'raster.scissor', 'vertex_data', 'draw.counts'))
def b10(d):
    raster(d, cull='back', front_face='ccw', scissor=(9, 9, 43, 41))
    set_vertices(d, T((-0.9, -0.8), (0.7, -0.8), (-0.1, 0.8), (0.5, 0.25, 0.75, 1.0), 0.5) + T((0.0, 0.1), (-0.6, 0.7), (0.7, 0.7), BLUE, 0.5))
    draws(d, [{'vertex_count': 6}])
    return d


@combo('b11_tex_bc1_mirror_nearest', 'B', 'r_tex_bc1',
       'BC1 texture (16x16) read with a nearest sampler with mirror_repeat addressing and texture coordinates up to 2.5 (BC1 + mirror, never captured together) with a scissor and an off-centre viewport',
       ('texture.sampler', 'raster.viewport', 'raster.scissor', 'vertex_data'))
def b11(d):
    raster(d, viewport=(4, 4, 56, 56, 0.0, 1.0), scissor=(8, 8, 46, 44))
    d['resources']['samplers'][0].update(address_s='mirror_repeat', address_t='mirror_repeat', address_r='mirror_repeat')
    v = V(-0.9, -0.8, 0.5, WHITE, (0.0, 2.5)) + V(0.9, -0.8, 0.5, WHITE, (2.5, 2.5)) + V(0.9, 0.8, 0.5, WHITE, (2.5, 0.0)) + V(-0.9, -0.8, 0.5, WHITE, (0.0, 2.5)) + V(0.9, 0.8, 0.5, WHITE, (2.5, 0.0)) + V(-0.9, 0.8, 0.5, WHITE, (0.0, 0.0))
    set_vertices(d, v)
    return d


@combo('b12_tex_rgba8_repeat_cull', 'B', 'r_tex_nearest',
       'rgba8 mip-mapped texture read with a NEAREST sampler and repeat addressing (the captured repeat scene is linear) and texture coordinates up to 3 x 2, with back culling with ccw front, a viewport and a scissor',
       ('texture.sampler', 'raster.cull', 'raster.viewport', 'raster.scissor', 'vertex_data'))
def b12(d):
    raster(d, viewport=(2, 2, 60, 60, 0.0, 1.0), scissor=(5, 5, 50, 52), cull='back', front_face='ccw')
    d['resources']['samplers'][0].update(address_s='repeat', address_t='repeat', address_r='repeat')
    v = V(-0.8, -0.8, 0.5, WHITE, (0.0, 2.0)) + V(0.8, -0.8, 0.5, WHITE, (3.0, 2.0)) + V(0.8, 0.8, 0.5, WHITE, (3.0, 0.0)) + V(-0.8, -0.8, 0.5, WHITE, (0.0, 2.0)) + V(0.8, 0.8, 0.5, WHITE, (3.0, 0.0)) + V(-0.8, 0.8, 0.5, WHITE, (0.0, 0.0))
    set_vertices(d, v)
    return d


@combo('b13_msaa4_depth_cull_zrange', 'B', 'r3_ms4_depth',
       'MSAA 4x with a depth32f attachment (stored): depth function less_equal on the second draw, a depth range 0.2..0.8, a scissor, an off-centre viewport and back culling with ccw front; three triangles in two draws (multisampled depth + free raster state)',
       ('raster.cull', 'raster.viewport', 'raster.depth_range', 'raster.scissor', 'ds.depth_compare', 'vertex_data', 'draw.counts'))
def b13(d):
    raster(d, viewport=(4, 6, 56, 52, 0.2, 0.8), scissor=(8, 10, 44, 40), cull='back', front_face='ccw')
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('less_equal', True)})
    vb = T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), RED, 0.5)                                       # draw 0: red, z 0.5 -> 0.5
    vb += T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), GREEN, 0.5)                                     # draw 1: green, the same z: less_equal passes where red is (equal depth)
    vb += T((-0.6, 0.2), (0.0, 0.8), (0.6, 0.2), BLUE, 0.0)                                        # cw: back, culled although nearest
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 6}])
    return d


@combo('b14_depthout_ge_clear0', 'B', 'r_depth_out',
       'fragment depth output (the shader writes 0.4) with depth cleared to 0.0 and the compare functions greater (first draw) and greater_equal (second draw: equal depth passes), different from the captured less / less',
       ('ds.depth_compare', 'target.clear_depth', 'vertex_data', 'draw.counts'))
def b14(d):
    d['targets']['depth']['clear'] = 0.0
    set_ds(d, {'ds_default': ds(), 'ds0': ds('greater', True), 'ds1': ds('greater_equal', True)})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.9) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.1)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d



# ---------------------------------------------------------------- tier C: bound-property mixes no captured key has (not buildable today)
def _c_depth_blend(d):
    blend = {'enabled': True, 'rgb_op': 'add', 'alpha_op': 'add', 'src_rgb': 'src_alpha', 'dst_rgb': 'one_minus_src_alpha', 'src_alpha': 'one', 'dst_alpha': 'zero'}
    for p in d['pipelines']:
        p['color_attachments'][0]['blend'] = dict(blend)
    return blend


@combo('c01_depth_blend_2draw', 'C', 'r_dep_d32',
       'depth test less + alpha blend + two overlapping triangles in two draws (the pipeline with depth32f AND blend does not exist in any capture)', ('pipeline.blend',))
def c01(d):
    _c_depth_blend(d)
    set_vertices(d, T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), (0.0, 1.0, 0.0, 0.5), 0.3) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), (1.0, 0.0, 0.0, 0.5), 0.7))
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('c02_depth_blend_msaa4_2draw', 'C', 'r3_ms4_sr',
       'the brief\'s example: depth + blend + MSAA 4x + two draws (pipeline with depth32f, blend and 4 samples; pass programs for a multisampled colour + depth pass)', ('pipeline.blend', 'target.depth', 'pipeline.samples'))
def c02(d):
    _c_depth_blend(d)
    _add_depth(d, 4)
    set_vertices(d, T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), (0.0, 1.0, 0.0, 0.5), 0.3) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), (1.0, 0.0, 0.0, 0.5), 0.7))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('less', True)})
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}])
    return d


def _add_depth(d, samples=1, fmt='depth32_float', store='store'):
    dep = copy.deepcopy(load('r_dep_d32')['targets']['depth'])
    dep['format'] = fmt
    dep['samples'] = samples
    dep['store'] = store
    dep['texture']['format'] = fmt
    if samples > 1:
        dep['texture'].update(type='2d_multisample', samples=samples, storage='private')
    d['targets']['depth'] = dep
    for p in d['pipelines']:
        p['depth_format'] = fmt


@combo('c03_msaa4_depth', 'C', 'r3_ms4_sr',
       'MSAA 4x with a depth32f attachment (the builder also refuses it: rule msaa_depth missing; no captured key has samples 4 + depth)', ('target.depth', 'pipeline.samples'))
def c03(d):
    _add_depth(d, 4, store='dontcare')
    set_vertices(d, T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), RED, 0.3) + T((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.7))
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True)})
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds0', 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('c04_mrt4_writemasks', 'C', 'r_mrt4',
       'four render targets with per-target write masks rb / a / g / rgba (pipeline colour write masks are in the key; r_mrt4 has rgba on all four)', ('pipeline.write_mask',))
def c04(d):
    masks = ['rb', 'a', 'g', 'rgba']
    for p in d['pipelines']:
        for c, m in zip(p['color_attachments'], masks):
            c['write_mask'] = m
    return d


@combo('c05_tex_depth', 'C', 'r_tex_bc1',
       'textured draw (BC1 + nearest sampler) on a pass with a depth32f attachment and two draws (no textured pass has depth; no depth pass has a texture)', ('target.depth', 'draw.counts'))
def c05(d):
    _add_depth(d)
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True)})
    d['draws'] = [copy.deepcopy(d['draws'][0]), copy.deepcopy(d['draws'][0])]
    for x in d['draws']:
        x['depth_stencil'] = 'ds0'
    d['draws'][1]['first_vertex'] = 0
    return d


@combo('c06_tex_blend', 'C', 'r_tex_bc1',
       'textured draw with alpha blending (the fragment program of fs_tex with a blend epilogue is not in any capture)', ('pipeline.blend',))
def c06(d):
    _c_depth_blend(d)
    for p in d['pipelines']:
        p['depth_format'] = None
    return d


@combo('c07_depth_cmp3', 'C', 'r_dep_d32',
       'three overlapping triangles in three draws with the depth functions less, greater_equal and not_equal (no captured depth pass has three draws)', ('draw.counts', 'ds.depth_compare'))
def c07(d):
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('greater_equal', True), 'ds2': ds('not_equal', True)})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.4) + T((-0.5, -0.6), (0.8, -0.6), (0.2, 0.8), GREEN, 0.6) + T((-0.6, -0.3), (0.7, -0.3), (0.0, 0.9), BLUE, 0.5)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds2', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@combo('c08_bias_equal3', 'C', 'r_dep_d32',
       'depth bias + depth equal in a second and third draw (three draws; the captured bias pass has two)', ('draw.counts', 'raster.depth_bias'))
def c08(d):
    rs1 = copy.deepcopy(d['raster_states']['rs0'])
    rs1['depth_bias'] = {'constant': -1000000.0, 'slope': 0.0, 'clamp': 0.0}
    d['raster_states']['rs1'] = rs1
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True), 'ds1': ds('equal', False)})
    vb = T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), RED, 0.5) * 1 + T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), GREEN, 0.5) + T((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.7), BLUE, 0.5)
    set_vertices(d, vb)
    draws(d, [{'ds': 'ds0', 'raster': 'rs0', 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'raster': 'rs1', 'first_vertex': 3, 'vertex_count': 3}, {'ds': 'ds1', 'raster': 'rs1', 'first_vertex': 6, 'vertex_count': 3}])
    return d


@combo('c09_stencil_nocolour_mask', 'C', 'r_st_repl_ne',
       'stencil replace pass with colour writes off (write mask none) on depth32f_stencil8, then a stencil-tested draw (the pipeline with an empty colour write mask on a stencil pass does not exist)', ('pipeline.write_mask',))
def c09(d):
    set_ds(d, {'ds_default': ds(), 'ds0': ds('always', False, front={'pass_op': 'replace'}), 'ds1': ds('always', False, front={'compare': 'equal'})})
    for p in d['pipelines']:
        p['color_attachments'][0]['write_mask'] = ''
    draws(d, [{'ds': 'ds0', 'stencil_ref': 7, 'first_vertex': 0, 'vertex_count': 3}, {'ds': 'ds1', 'stencil_ref': 7, 'first_vertex': 3, 'vertex_count': 3}])
    return d


@combo('c10_bgra8_blend_depth', 'C', 'r_dep_d32',
       'bgra8 target with alpha blend and a depth32f attachment (other format + blend + depth)', ('pipeline.blend', 'target.format'))
def c10(d):
    _c_depth_blend(d)
    d['targets']['color'][0]['format'] = 'bgra8_unorm'
    d['targets']['color'][0]['texture']['format'] = 'bgra8_unorm'
    for p in d['pipelines']:
        p['color_attachments'][0]['format'] = 'bgra8_unorm'
    return d


@combo('c11_inst_depth', 'C', 'r_inst',
       'instancing (vs_inst) on a pass with a depth32f attachment and depth test less (vs_inst + fs_vary has no depth key)', ('target.depth', 'draw.instances'))
def c11(d):
    _add_depth(d)
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True)})
    draws(d, [{'ds': 'ds0', 'instance_count': 3}])
    return d


@combo('c12_msaa4_blend', 'C', 'r3_ms4_sr',
       'MSAA 4x resolve with alpha blending of overlapping translucent triangles (blend + 4 samples; no multisampled pipeline has blend)', ('pipeline.blend', 'pipeline.samples'))
def c12(d):
    _c_depth_blend(d)
    set_vertices(d, T((-0.9, -0.8), (0.5, -0.8), (-0.2, 0.8), (1.0, 0.0, 0.0, 0.5), 0.5) + T((-0.5, -0.6), (0.9, -0.6), (0.2, 0.9), (0.0, 1.0, 0.0, 0.5), 0.5))
    draws(d, [{'vertex_count': 6}])
    return d


@combo('c13_strip_depth', 'C', 'r_tstrip',
       'triangle strip with a depth32f attachment and depth test (strip + depth: no captured depth pass uses strips)', ('target.depth',))
def c13(d):
    _add_depth(d)
    set_ds(d, {'ds_default': ds(), 'ds0': ds('less', True)})
    draws(d, [{'ds': 'ds0'}])
    return d


# ---------------------------------------------------------------- generation
def description(name):
    c = COMBOS[name]
    return finish(c, c.build(load(c.base)))


def dumps(d):
    return json.dumps(d, indent=1, sort_keys=False) + '\n'


def main(argv=None):
    os.makedirs(OUT, exist_ok=True)
    for name in COMBOS:
        with open(os.path.join(OUT, name + '.json'), 'w') as f:
            f.write(dumps(description(name)))
    print('%d combination descriptions written to %s' % (len(COMBOS), OUT))
    return 0


if __name__ == '__main__':
    sys.exit(main())

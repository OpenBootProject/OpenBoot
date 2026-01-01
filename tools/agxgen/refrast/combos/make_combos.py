# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generator of the six COMBINATION scene descriptions (combos/*.json): scenes that combine properties in a way no capture has.  Deterministic; run
`python3 -m tools.agxgen.refrast.combos.make_combos` to rewrite the files (a test checks they are unchanged).  They reuse the shader functions of the corpus
(vs_main + fs_vary read Vtx records: float4 pos, float4 colour, float2 uv, pad) so the rasteriser needs no new shader.  The hand-computed expectations are in
tests/test_refrast_combos.py.
"""
import copy
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SCENES = os.path.join(os.path.dirname(os.path.dirname(HERE)), 'scenes')


def tmpl():
    with open(os.path.join(SCENES, 'r_depth_always.json')) as f:
        return json.load(f)


def vtx(pos, col, uv=(0.0, 0.0)):
    return list(pos) + list(col) + list(uv) + [0.0, 0.0]


def tri(a, b, c, col, z):
    return vtx((a[0], a[1], z, 1.0), col) + vtx((b[0], b[1], z, 1.0), col) + vtx((c[0], c[1], z, 1.0), col)


FACE = {'compare': 'always', 'fail_op': 'keep', 'depth_fail_op': 'keep', 'pass_op': 'keep', 'read_mask': 255, 'write_mask': 255}
BLEND_OFF = {'enabled': False, 'rgb_op': 'add', 'alpha_op': 'add', 'src_rgb': 'one', 'dst_rgb': 'zero', 'src_alpha': 'one', 'dst_alpha': 'zero'}
VIEW = lambda x=0.0, y=0.0, w=64.0, h=64.0: {'x': x, 'y': y, 'w': w, 'h': h, 'znear': 0.0, 'zfar': 1.0}


def raster(**kw):
    r = {'viewports': [VIEW()], 'scissors': None, 'cull': 'none', 'front_face': 'cw', 'fill': 'fill', 'depth_clip': 'clip', 'depth_bias': None, 'rasterization_enabled': True}
    r.update(kw)
    return r


def ds(compare='always', write=False, front=None, back=None):
    f = dict(FACE, **(front or {}))
    b = dict(FACE, **(back if back is not None else (front or {})))
    return {'depth_compare': compare, 'depth_write': write, 'front_stencil': f, 'back_stencil': b}


def pipeline(name, colors, depth_fmt=None, stencil_fmt=None, samples=1, vs='vs_main', fs='fs_vary'):
    return {'name': name, 'kind': 'render', 'vs': vs, 'fs': fs, 'tile_function': None, 'vertex_layout': None,
            'color_attachments': colors, 'depth_format': depth_fmt, 'stencil_format': stencil_fmt, 'sample_count': samples, 'alpha_to_coverage': False,
            'input_primitive_topology': 'unspecified', 'tessellation': None, 'mesh': None, 'threadgroup_size_matches_tile_size': None}


def pcol(index, blend=None, mask='rgba', fmt='rgba8_unorm'):
    return {'index': index, 'format': fmt, 'blend': blend or dict(BLEND_OFF), 'write_mask': mask}


def draw(pipe, rast, dss, first=0, count=3, ref=0, bc=(0.0, 0.0, 0.0, 0.0)):
    return {'kind': 'draw', 'pipeline': pipe, 'raster': rast, 'depth_stencil': dss, 'stencil_ref': ref, 'blend_constant': list(bc), 'primitive': 'triangles', 'vertex_count': count,
            'first_vertex': first, 'instance_count': 1, 'base_instance': 0, 'base_vertex': 0, 'index': None, 'indirect': None, 'visibility': None,
            'bindings': [{'stage': 'vertex', 'kind': 'buffer', 'slot': 0, 'resource': 'vertex', 'offset': 0, 'data': None}]}


def color_target(index, fmt='rgba8_unorm', samples=1, store='store', clear=(0.0, 0.0, 0.0, 1.0), name=None):
    t = tmpl()['targets']['color'][0]
    t = copy.deepcopy(t)
    t['index'] = index
    t['format'] = fmt
    t['samples'] = samples
    t['clear'] = list(clear)
    t['store'] = store
    t['texture']['name'] = name or 'color%d' % index
    t['texture']['format'] = fmt
    if samples > 1:
        t['texture']['type'] = '2d_multisample'
        t['texture']['samples'] = samples
        t['texture']['storage'] = 'private'
        t['texture']['usage'] = ['render_target']
        t['resolve'] = dict(tmpl()['targets']['color'][0]['texture'], name='color%d' % index, format=fmt)
    return t


def depth_target(fmt='depth32_float', clear=1.0, store='store', samples=1):
    t = copy.deepcopy(tmpl()['targets']['depth'])
    t['format'] = fmt
    t['clear'] = clear
    t['store'] = store
    t['samples'] = samples
    t['texture']['format'] = fmt
    t['texture']['samples'] = samples
    if samples > 1:
        t['texture']['type'] = '2d_multisample'
        t['texture']['storage'] = 'private'
    return t


def stencil_target(fmt='depth32_float_stencil8', clear=0, store='store'):
    t = copy.deepcopy(tmpl()['targets']['depth'])
    t.update(format=fmt, clear=clear, store=store)
    t['texture']['format'] = fmt
    return t


def scene(name, why, targets, vertex, rasters, dss, pipelines, draws):
    d = tmpl()
    d['name'] = name
    d['provenance'] = {'source_file': 'tools/agxgen/refrast/combos/make_combos.py', 'source_line': 0, 'table': 'refrast combination scene (no capture exists)', 'run_function': 'none',
                       'why': why, 'gate': None, 'table_row': {}, 'captured_pass': 'none: this description has never been run on a GPU', 'notes': []}
    d['creation_order'] = ['queue', 'targets', 'pipelines', 'buffers']          # no program creates these scenes; the order of the run_render2 / run_r3_geom class (buffer after the pipeline state), which is what the earlier harness policy gave them
    d['targets'] = targets
    d['resources']['buffers'] = [{'name': 'vertex', 'size': len(vertex) * 4, 'storage': 'shared', 'contents': [{'f32': vertex}], 'note': None}]
    d['raster_states'] = rasters
    d['depth_stencil_states'] = dss
    d['pipelines'] = pipelines
    d['draws'] = draws
    d['notes'] = ['combination scene for the reference rasteriser; no capture exists, see tests/test_refrast_combos.py for the hand-computed pixels']
    keep = {k: d['shaders'][k] for k in ('vs_main', 'fs_vary')}
    d['shaders'] = keep
    return d


def targets(color, depth=None, stencil=None, w=64, h=64):
    return {'width': w, 'height': h, 'layers': 1, 'render_target_array_length': None, 'color': color, 'depth': depth, 'stencil': stencil, 'visibility_buffer': None}


def combos():
    out = {}
    # 1. depth test (less) + alpha blend + two overlapping triangles in two draws.  A (near, z 0.3, green, alpha 0.5) first, B (far, z 0.7, red, alpha 0.5) second:
    # where both cover, B fails the depth test and the pixel keeps A's blend; where only B covers, B blends over the clear colour.
    blend = {'enabled': True, 'rgb_op': 'add', 'alpha_op': 'add', 'src_rgb': 'src_alpha', 'dst_rgb': 'one_minus_src_alpha', 'src_alpha': 'one', 'dst_alpha': 'zero'}
    vb = tri((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), (0.0, 1.0, 0.0, 0.5), 0.3) + tri((-0.4, -0.6), (0.8, -0.6), (0.2, 0.8), (1.0, 0.0, 0.0, 0.5), 0.7)
    out['combo_depth_blend_2draw'] = scene(
        'combo_depth_blend_2draw', 'depth test less + alpha blend + two overlapping triangles in two draws',
        targets([color_target(0, clear=(0.0, 0.0, 0.0, 1.0))], depth_target()), vb, {'rs0': raster()},
        {'ds_default': ds(), 'ds_less': ds('less', True)}, [pipeline('pso0', [pcol(0, blend)], 'depth32_float')],
        [draw('pso0', 'rs0', 'ds_less', 0), draw('pso0', 'rs0', 'ds_less', 3)])
    # 2. viewport (8, 8, 48, 48) + scissor (16, 16, 32, 32) + back-face culling with ccw front: the red triangle (bottom left, bottom right, top) is counter-clockwise on the
    # screen = front -> drawn; the blue one has the same corners in the reverse order = clockwise = back -> culled (it would overwrite the red one if it were drawn)
    vb = tri((-0.9, -0.9), (0.9, -0.9), (0.0, 0.9), (1.0, 0.0, 0.0, 1.0), 0.5)
    vb += tri((-0.9, -0.9), (0.0, 0.9), (0.9, -0.9), (0.0, 0.0, 1.0, 1.0), 0.5)
    out['combo_scissor_cull_viewport'] = scene(
        'combo_scissor_cull_viewport', 'scissor + back cull + viewport', targets([color_target(0)]), vb,
        {'rs0': raster(viewports=[VIEW(8.0, 8.0, 48.0, 48.0)], scissors=[{'x': 16, 'y': 16, 'w': 32, 'h': 32}], cull='back', front_face='ccw')},
        {'ds_default': ds()}, [pipeline('pso0', [pcol(0)])], [draw('pso0', 'rs0', 'ds_default', 0, 6)])
    # 3. stencil mask then draw: draw 1 writes stencil 1 inside a triangle (no colour write), draw 2 draws a large triangle only where stencil == 1
    vb = tri((-0.6, -0.6), (0.6, -0.6), (0.0, 0.6), (0.0, 0.0, 0.0, 1.0), 0.5) + tri((-1.0, -1.0), (3.0, -1.0), (-1.0, 3.0), (0.0, 1.0, 1.0, 1.0), 0.5)
    out['combo_stencil_mask_then_draw'] = scene(
        'combo_stencil_mask_then_draw', 'stencil mask draw then stencilled draw', targets([color_target(0)], depth_target('depth32_float_stencil8'), stencil_target()), vb, {'rs0': raster()},
        {'ds_default': ds(), 'ds_mask': ds('always', False, {'compare': 'always', 'pass_op': 'replace'}), 'ds_use': ds('always', False, {'compare': 'equal'})},
        [pipeline('pso_mask', [pcol(0, mask='')], 'depth32_float_stencil8', 'depth32_float_stencil8'), pipeline('pso_use', [pcol(0)], 'depth32_float_stencil8', 'depth32_float_stencil8')],
        [draw('pso_mask', 'rs0', 'ds_mask', 0, 3, ref=1), draw('pso_use', 'rs0', 'ds_use', 3, 3, ref=1)])
    # 4. MSAA 4x + depth + resolve: a near triangle (z 0.3, red) and a far one (z 0.7, blue) overlapping, depth less
    vb = tri((-0.8, -0.8), (0.4, -0.8), (-0.2, 0.8), (1.0, 0.0, 0.0, 1.0), 0.3) + tri((-0.4, -0.7), (0.8, -0.7), (0.2, 0.9), (0.0, 0.0, 1.0, 1.0), 0.7)
    out['combo_msaa4_depth'] = scene(
        'combo_msaa4_depth', 'MSAA 4x with depth test, resolve', targets([color_target(0, samples=4, store='resolve')], depth_target(samples=4, store='dontcare')), vb, {'rs0': raster()},
        {'ds_default': ds(), 'ds_less': ds('less', True)}, [pipeline('pso0', [pcol(0)], 'depth32_float', samples=4)],
        [draw('pso0', 'rs0', 'ds_less', 0), draw('pso0', 'rs0', 'ds_less', 3)])
    # 5. two colour targets with different write masks: fs_mrt writes colour 0 = in.col, colour 1 = in.col.gbra; target 0 keeps r and b, target 1 keeps a only
    vb = tri((-0.8, -0.8), (0.8, -0.8), (0.0, 0.8), (0.9, 0.3, 0.1, 0.5), 0.5)
    d5 = scene('combo_mrt_writemask', 'MRT with different write masks', targets([color_target(0, clear=(0.2, 0.4, 0.6, 0.8)), color_target(1, clear=(0.2, 0.4, 0.6, 0.8))]), vb, {'rs0': raster()},
               {'ds_default': ds()}, [pipeline('pso0', [pcol(0, mask='rb'), pcol(1, mask='a')], fs='fs_mrt')], [draw('pso0', 'rs0', 'ds_default', 0, 3)])
    src = json.load(open(os.path.join(SCENES, 'r_mrt4.json')))
    d5['shaders']['fs_mrt'] = src['shaders']['fs_mrt']
    out['combo_mrt_writemask'] = d5
    # 6. depth bias + equal depth: draw 1 (tilted triangle, z from 0.3 to 0.7, constant bias 1000 and slope 2) writes depth; draw 2 the same triangle and the same bias with compare
    # equal passes everywhere the triangle covers; draw 3 without bias with compare equal fails everywhere
    verts = [(-0.8, -0.8, 0.3), (0.8, -0.8, 0.5), (0.0, 0.8, 0.7)]
    def tz(col):
        return sum((vtx((x, y, z, 1.0), col) for x, y, z in verts), [])
    vb = tz((1.0, 0.0, 0.0, 1.0)) + tz((0.0, 1.0, 0.0, 1.0)) + tz((0.0, 0.0, 1.0, 1.0))
    bias = {'constant': 1000.0, 'slope': 2.0, 'clamp': 0.0}
    out['combo_bias_equal'] = scene(
        'combo_bias_equal', 'depth bias + depth compare equal', targets([color_target(0)], depth_target()), vb,
        {'rs0': raster(), 'rs_bias': raster(depth_bias=bias)}, {'ds_default': ds(), 'ds_w': ds('always', True), 'ds_eq': ds('equal', False)},
        [pipeline('pso0', [pcol(0)], 'depth32_float')],
        [draw('pso0', 'rs_bias', 'ds_w', 0), draw('pso0', 'rs_bias', 'ds_eq', 3), draw('pso0', 'rs0', 'ds_eq', 6)])
    return out


def main():
    for name, d in combos().items():
        with open(os.path.join(HERE, name + '.json'), 'w') as f:
            f.write(json.dumps(d, indent=1) + '\n')
        print(name)


if __name__ == '__main__':
    main()

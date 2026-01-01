#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""agxgen build-scene: the interchange format "agxgen-buildscene/1" and its loader / dumper / builder.

A build scene is a PURE description of one render pass of the class the user-mode driver generator produces: targets, one pipeline (shader keys, primitive, depth state, blend off), vertex / index
data, viewport / scissor, at most one texture + sampler, draws.  It names no GPU address and no captured scene.  The same JSON is produced by the C generator of the Windows driver; the outputs are
compared byte for byte (README.md section "Build scene format").  The format is closed: an unknown key, an unknown enum value or an unsupported combination is an error, never ignored.

    python3 -m tools.agxgen build-scene <scene.json> <out.rpl> [--shaders DIR] [--pack FILE]
    python3 -m tools.agxgen dump-scene  <set.json> <out.scene.json>        (set.json = the description sidecar of a set, agxgen-scene/1)

Functions: `validate(sd)`, `to_desc(sd, shaders)` (-> agxgen-scene/1 dict, the builder's input), `from_desc(desc)` (the dumper; refuses a description it cannot represent exactly), `build(...)`.
Shader keys are resolved by the shader table (`shaders.json`, ShaderTable): key -> stage, the shader source text of the description, the GLSL text refrast evaluates, the code record.
"""
import copy
import json
import os
import struct
import sys

try:
    from . import blobstore, s1, s2b, scenedesc
    from .refrast import shaders as RS
except ImportError:                                   # run as a script from tools/agxgen
    import blobstore, s1, s2b, scenedesc
    from refrast import shaders as RS

FORMAT = 'agxgen-buildscene'
VERSION = 1
TABLE_FORMAT = 'agxgen-shaders'

# the Metal prelude text every scene of the class carries in its shader entries (scene descriptions of the corpus-3 render scenes; a key of the donor lookup hashes it)
PRELUDE = ('#include <metal_stdlib>\nusing namespace metal;\nstruct Vtx { float4 pos; float4 col; float2 uv; float2 pad; };\nstruct VOut { float4 pos [[position]]; float4 col; float2 uv; };\n'
           'struct VOutP { float4 pos [[position]]; float4 col; float2 uv; float psize [[point_size]]; };\n'
           'struct VBig { float4 pos [[position]]; float4 a; float4 b; float4 c; float4 d; float4 e; float4 f; float4 g; float4 h; };\n')
TEX_RULE = ("texel8(x, y, level, slice): bytes r = (0x10*x + 1 + slice*64) & 0xff, g = (0x10*y + 2) & 0xff, b = (0x40 + level*0x30 + slice*8 + (x ^ y)) & 0xff, a = 0xff; x, y are texel coordinates inside the mip "
            "level; applied to every texel of every level / slice / plane, rows tightly packed; for a 3-D texture the texel (x, y, z) uses x' = x + z and slice' = z")
TEX_GENERATORS = ('texel8_pattern',)
SEGMENT_KEYS = ('f32', 'u32', 'u16', 'u8', 'hex')
PROVENANCE = {'source_file': 'tools/agxgen/bscene.py', 'source_line': 0, 'table': 'agxgen-buildscene/1', 'run_function': 'run_render', 'why': None, 'gate': None, 'table_row': {},
              'captured_pass': 'a pass of the build scene class (no capture)', 'notes': []}


class SceneError(ValueError):
    """the build scene is malformed or asks for something the builder does not support"""


# ------------------------------------------------------------------------------------------------ validation
def _closed(d, keys, where, required=None):
    if not isinstance(d, dict):
        raise SceneError('%s: an object is required' % where)
    extra = sorted(set(d) - set(keys))
    if extra:
        raise SceneError('%s: unknown key(s) %s' % (where, extra))
    for k in (keys if required is None else required):
        if k not in d:
            raise SceneError('%s: missing key %r' % (where, k))


def _enum(v, values, where):
    if v not in values:
        raise SceneError('%s: %r is not one of %s' % (where, v, list(values)))


def _num(v, where):
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise SceneError('%s: a number is required' % where)


def _int(v, where, lo=0):
    if isinstance(v, bool) or not isinstance(v, int) or v < lo:
        raise SceneError('%s: an integer >= %d is required' % (where, lo))


def segment_bytes(data, where='data'):
    """the bytes of a data value: a list of segments, each {"f32": [..]} | {"u32": [..]} | {"u16": [..]} | {"u8": [..]} | {"hex": "<hex digits>"} (little endian)"""
    if not isinstance(data, list) or not data:
        raise SceneError('%s: a non-empty list of segments is required' % where)
    out = bytearray()
    for i, s in enumerate(data):
        if not isinstance(s, dict) or len(s) != 1 or next(iter(s)) not in SEGMENT_KEYS:
            raise SceneError('%s[%d]: exactly one of %s is required' % (where, i, list(SEGMENT_KEYS)))
        k, v = next(iter(s.items()))
        try:
            if k == 'hex':
                out += bytes.fromhex(v)
            elif k == 'f32':
                out += struct.pack('<%df' % len(v), *v)
            elif k == 'u32':
                out += struct.pack('<%dI' % len(v), *v)
            elif k == 'u16':
                out += struct.pack('<%dH' % len(v), *v)
            else:
                out += bytes(v)
        except (ValueError, TypeError, struct.error) as e:
            raise SceneError('%s[%d]: %s' % (where, i, e))
    return bytes(out)


def validate(sd):
    _closed(sd, ('format', 'version', 'name', 'why', 'target', 'pipeline', 'viewport', 'scissor', 'vertex_buffer', 'index_buffer', 'texture', 'sampler', 'draws'), 'scene',
            required=('format', 'version', 'name', 'target', 'pipeline', 'viewport', 'scissor', 'vertex_buffer', 'index_buffer', 'texture', 'sampler', 'draws'))
    if sd['format'] != FORMAT or sd['version'] != VERSION:
        raise SceneError('format %r version %r: this loader reads %s/%d only' % (sd['format'], sd['version'], FORMAT, VERSION))
    if not isinstance(sd['name'], str) or not sd['name']:
        raise SceneError('name: a non-empty string is required')
    t = sd['target']
    _closed(t, ('width', 'height', 'color', 'depth'), 'target')
    _int(t['width'], 'target.width', 1)
    _int(t['height'], 'target.height', 1)
    if not isinstance(t['color'], list) or len(t['color']) not in (1, 4):
        raise SceneError('target.color: a list of 1 or 4 colour targets is required')
    for k, c in enumerate(t['color']):
        w = 'target.color[%d]' % k
        _closed(c, ('format', 'load', 'store', 'clear'), w)
        _enum(c['format'], scenedesc.FORMATS if len(t['color']) == 1 else ('rgba8_unorm',), w + '.format')
        _enum(c['load'], ('clear',), w + '.load')
        _enum(c['store'], ('store',), w + '.store')
        if not (isinstance(c['clear'], list) and len(c['clear']) == 4):
            raise SceneError('%s.clear: four numbers are required' % w)
        for x in c['clear']:
            _num(x, w + '.clear')
    if t['depth'] is not None:
        z = t['depth']
        _closed(z, ('format', 'load', 'store', 'clear', 'stencil'), 'target.depth', ('format', 'load', 'store', 'clear'))
        _enum(z['format'], ('depth32_float', 'depth32_float_stencil8', 'depth16_unorm'), 'target.depth.format')     # depth16_unorm: CAPTURE-G-GEN 10 (rules d16_pass, zls_planes)
        _enum(z['load'], ('clear',), 'target.depth.load')
        _enum(z['store'], ('store',), 'target.depth.store')
        _num(z['clear'], 'target.depth.clear')
        if (z['format'] == 'depth32_float_stencil8') != ('stencil' in z):
            raise SceneError('target.depth.stencil: given exactly when the format is depth32_float_stencil8')
        if 'stencil' in z:                    # the stencil plane of depth32_float_stencil8 (the D3D12 driver: D32_FLOAT_S8X24 / D24_UNORM_S8_UINT; CAPTURE-G-GEN 9)
            zs = z['stencil']
            _closed(zs, ('load', 'store', 'clear'), 'target.depth.stencil')
            _enum(zs['load'], ('clear',), 'target.depth.stencil.load')
            _enum(zs['store'], ('store', 'dontcare'), 'target.depth.stencil.store')
            _int(zs['clear'], 'target.depth.stencil.clear')
    p = sd['pipeline']
    _closed(p, ('vs', 'fs', 'depth_states', 'cull', 'front_face', 'fill', 'depth_clip', 'blend', 'write_mask'), 'pipeline')
    for k in ('vs', 'fs'):
        if not isinstance(p[k], str) or not p[k]:
            raise SceneError('pipeline.%s: a shader key is required' % k)
    if not isinstance(p['depth_states'], list) or not p['depth_states']:
        raise SceneError('pipeline.depth_states: a non-empty list is required')
    for k, st in enumerate(p['depth_states']):
        _closed(st, ('compare', 'write', 'front_stencil', 'back_stencil'), 'pipeline.depth_states[%d]' % k, ('compare', 'write'))
        if ('front_stencil' in st) != ('back_stencil' in st) or ('front_stencil' in st and (t['depth'] is None or 'stencil' not in t['depth'])):
            raise SceneError('pipeline.depth_states[%d]: both stencil faces, and only with a stencil plane' % k)
        for fk in ('front_stencil', 'back_stencil'):
            if fk in st:
                f = st[fk]
                w = 'pipeline.depth_states[%d].%s' % (k, fk)
                _closed(f, ('compare', 'fail_op', 'depth_fail_op', 'pass_op', 'read_mask', 'write_mask'), w)
                _enum(f['compare'], scenedesc.COMPARE, w + '.compare')
                for o in ('fail_op', 'depth_fail_op', 'pass_op'):
                    _enum(f[o], scenedesc.STENCIL_OPS, w + '.' + o)
                _int(f['read_mask'], w + '.read_mask')
                _int(f['write_mask'], w + '.write_mask')
        _enum(st['compare'], scenedesc.COMPARE, 'pipeline.depth_states[%d].compare' % k)
        if not isinstance(st['write'], bool):
            raise SceneError('pipeline.depth_states[%d].write: a boolean is required' % k)
        if t['depth'] is None and (st['compare'] != 'always' or st['write']):
            raise SceneError('pipeline.depth_states[%d]: a depth test needs a depth target' % k)
    _enum(p['cull'], ('none', 'front', 'back'), 'pipeline.cull')
    _enum(p['front_face'], ('cw', 'ccw'), 'pipeline.front_face')
    _enum(p['fill'], ('fill', 'lines'), 'pipeline.fill')
    _enum(p['depth_clip'], ('clip', 'clamp'), 'pipeline.depth_clip')
    _enum(p['blend'], ('off',), 'pipeline.blend')
    _enum(p['write_mask'], ('rgba',), 'pipeline.write_mask')
    v = sd['viewport']
    _closed(v, ('x', 'y', 'w', 'h', 'znear', 'zfar'), 'viewport')
    for k in v:
        _num(v[k], 'viewport.%s' % k)
    if sd['scissor'] is not None:
        _closed(sd['scissor'], ('x', 'y', 'w', 'h'), 'scissor')
        for k in sd['scissor']:
            _int(sd['scissor'][k], 'scissor.%s' % k)
    vb = sd['vertex_buffer']
    _closed(vb, ('slot', 'data'), 'vertex_buffer')
    _enum(vb['slot'], (0,), 'vertex_buffer.slot')
    segment_bytes(vb['data'], 'vertex_buffer.data')
    ib = sd['index_buffer']
    if ib is not None:
        _closed(ib, ('type', 'data'), 'index_buffer')
        _enum(ib['type'], ('u16', 'u32'), 'index_buffer.type')
        segment_bytes(ib['data'], 'index_buffer.data')
    tx = sd['texture']
    if tx is not None:
        _closed(tx, ('slot', 'format', 'width', 'height', 'mip_levels', 'contents'), 'texture')
        _enum(tx['slot'], (0,), 'texture.slot')
        _enum(tx['format'], ('rgba8_unorm',), 'texture.format')
        _int(tx['width'], 'texture.width', 1)
        _int(tx['height'], 'texture.height', 1)
        _int(tx['mip_levels'], 'texture.mip_levels', 1)
        _enum(tx['contents'], TEX_GENERATORS, 'texture.contents')
        if sd['sampler'] is None:
            raise SceneError('texture: a sampler is required')
    sm = sd['sampler']
    if sm is not None:
        if tx is None:
            raise SceneError('sampler: a texture is required')
        _closed(sm, ('slot', 'min_filter', 'mag_filter', 'mip_filter', 'address_s', 'address_t', 'address_r', 'max_anisotropy', 'lod_min_clamp', 'lod_max_clamp', 'compare', 'border_color',
                     'normalized_coordinates'), 'sampler')
        _enum(sm['slot'], (0,), 'sampler.slot')
        _enum(sm['min_filter'], ('nearest', 'linear'), 'sampler.min_filter')
        _enum(sm['mag_filter'], ('nearest', 'linear'), 'sampler.mag_filter')
        _enum(sm['mip_filter'], ('none', 'nearest', 'linear'), 'sampler.mip_filter')
        for k in ('address_s', 'address_t', 'address_r'):
            _enum(sm[k], scenedesc.ADDRESS, 'sampler.' + k)
        _int(sm['max_anisotropy'], 'sampler.max_anisotropy', 1)
        _num(sm['lod_min_clamp'], 'sampler.lod_min_clamp')
        _num(sm['lod_max_clamp'], 'sampler.lod_max_clamp')
        _enum(sm['compare'], scenedesc.COMPARE, 'sampler.compare')
        _enum(sm['border_color'], ('transparent_black', 'opaque_black', 'opaque_white'), 'sampler.border_color')
        if not isinstance(sm['normalized_coordinates'], bool):
            raise SceneError('sampler.normalized_coordinates: a boolean is required')
    if not isinstance(sd['draws'], list) or not sd['draws']:
        raise SceneError('draws: a non-empty list is required')
    nvert = len(segment_bytes(vb['data'])) // 48
    for i, d in enumerate(sd['draws']):
        w = 'draws[%d]' % i
        if not isinstance(d, dict) or d.get('kind') not in ('draw', 'indexed'):
            raise SceneError('%s: kind is "draw" or "indexed"' % w)
        if d['kind'] == 'draw':
            ks = ('kind', 'primitive', 'depth_state', 'first', 'count', 'instances', 'base_instance')
        else:
            ks = ('kind', 'primitive', 'depth_state', 'index_offset', 'count', 'base_vertex', 'instances', 'base_instance', 'primitive_restart')
        _closed(d, ks + ('stencil_ref',), w, ks)
        if 'stencil_ref' in d:
            _int(d['stencil_ref'], w + '.stencil_ref')
        if d['kind'] != 'draw':
            if ib is None:
                raise SceneError('%s: an indexed draw needs an index_buffer' % w)
            _int(d['index_offset'], w + '.index_offset')
            _int(d['base_vertex'], w + '.base_vertex', -2 ** 31)
            if not isinstance(d['primitive_restart'], bool):
                raise SceneError('%s.primitive_restart: a boolean is required' % w)
        _enum(d['primitive'], ('triangles', 'triangle_strip', 'lines', 'line_strip'), w + '.primitive')          # LINES.md: rules.PRIMITIVE_ENUM without points (agx3c has no point-size output)
        _int(d['depth_state'], w + '.depth_state')
        if d['depth_state'] >= len(p['depth_states']):
            raise SceneError('%s.depth_state: %d names no entry of pipeline.depth_states' % (w, d['depth_state']))
        _int(d['count'], w + '.count', 1)
        _int(d['instances'], w + '.instances', 1)
        _int(d['base_instance'], w + '.base_instance')
        if d['kind'] == 'draw':
            _int(d['first'], w + '.first')
            if d['first'] + d['count'] > nvert:
                raise SceneError('%s: vertices %d..%d are outside the vertex buffer (%d vertices of 48 bytes)' % (w, d['first'], d['first'] + d['count'] - 1, nvert))
    return sd


# ------------------------------------------------------------------------------------------------ scene description -> agxgen-scene/1
def _stencil():
    return {'compare': 'always', 'fail_op': 'keep', 'depth_fail_op': 'keep', 'pass_op': 'keep', 'read_mask': 4294967295, 'write_mask': 4294967295}


def _texinfo(name, fmt, w, h, usage, mips=1):
    return {'name': name, 'type': '2d', 'format': fmt, 'width': w, 'height': h, 'depth': 1, 'array_length': 1, 'mip_levels': mips, 'samples': 1, 'storage': 'shared', 'usage': list(usage),
            'allow_gpu_optimized_contents': True, 'compression': 'lossless'}


def shader_entry(e):
    return {'stage': e['stage'], 'entry': e['name'], 'source': e['source'], 'prelude': PRELUDE, 'language_version': 'default', 'fast_math': True}


def to_desc(sd, shaders):
    """the agxgen-scene/1 description dict the builder takes for a build scene.  shaders: {key: table entry} (ShaderTable.entries or any mapping with stage / name / source)"""
    validate(sd)
    t = sd['target']
    w, h = t['width'], t['height']
    p = sd['pipeline']
    vs, fs = shaders[p['vs']], shaders[p['fs']]
    if vs['stage'] != 'vertex' or fs['stage'] != 'fragment':
        raise SceneError('pipeline: shader %r is a %s shader, %r a %s shader' % (p['vs'], vs['stage'], p['fs'], fs['stage']))
    vdata = segment_bytes(sd['vertex_buffer']['data'])
    buffers = [{'name': 'vertex', 'size': len(vdata), 'storage': 'shared', 'contents': _segments(sd['vertex_buffer']['data'])}]
    ib = sd['index_buffer']
    if ib is not None:
        buffers.append({'name': 'index', 'size': len(segment_bytes(ib['data'])), 'storage': 'shared', 'contents': _segments(ib['data'])})
    textures, samplers = [], []
    if sd['texture'] is not None:
        tx = sd['texture']
        textures.append({'name': 'source', 'type': '2d', 'format': tx['format'], 'width': tx['width'], 'height': tx['height'], 'depth': 1, 'array_length': 1, 'mip_levels': tx['mip_levels'],
                         'usage': ['shader_read'], 'storage': 'shared',
                         'contents': {'generator': tx['contents'], 'params': {'levels': tx['mip_levels'], 'slices': 1}, 'description': TEX_RULE}})
        sm = sd['sampler']
        samplers.append({'name': 'sampler0', 'min_filter': sm['min_filter'], 'mag_filter': sm['mag_filter'], 'mip_filter': sm['mip_filter'], 'address_s': sm['address_s'], 'address_t': sm['address_t'],
                         'address_r': sm['address_r'], 'max_anisotropy': sm['max_anisotropy'], 'lod_min_clamp': sm['lod_min_clamp'], 'lod_max_clamp': sm['lod_max_clamp'], 'compare': sm['compare'],
                         'border_color': sm['border_color'], 'normalized_coordinates': sm['normalized_coordinates']})
    depth = None
    if t['depth'] is not None:
        z = t['depth']
        depth = {'format': z['format'], 'width': w, 'height': h, 'samples': 1, 'load': z['load'], 'store': z['store'], 'clear': z['clear'], 'texture': _texinfo('depth', z['format'], w, h, ['render_target']),
                 'initial': {'kind': 'undefined', 'value': None}}
    stencil = None
    if t['depth'] is not None and 'stencil' in t['depth']:
        zs = t['depth']['stencil']
        stencil = {'format': t['depth']['format'], 'width': w, 'height': h, 'samples': 1, 'load': zs['load'], 'store': zs['store'], 'clear': zs['clear'], 'texture': depth['texture'],
                   'initial': {'kind': 'undefined', 'value': None}}
    dstates = {'ds%d' % k: {'depth_compare': st['compare'], 'depth_write': st['write'], 'front_stencil': dict(st['front_stencil']) if 'front_stencil' in st else _stencil(),
                            'back_stencil': dict(st['back_stencil']) if 'back_stencil' in st else _stencil()} for k, st in enumerate(p['depth_states'])}
    bindings = [{'stage': 'vertex', 'kind': 'buffer', 'slot': 0, 'resource': 'vertex', 'offset': 0, 'data': None}]
    if sd['texture'] is not None:
        bindings += [{'stage': 'fragment', 'kind': 'texture', 'slot': 0, 'resource': 'source', 'offset': None, 'data': None},
                     {'stage': 'fragment', 'kind': 'sampler', 'slot': 0, 'resource': 'sampler0', 'offset': None, 'data': None}]
    draws = []
    for d in sd['draws']:
        x = {'kind': 'draw' if d['kind'] == 'draw' else 'draw_indexed', 'pipeline': 'pso0', 'raster': 'rs0', 'depth_stencil': 'ds%d' % d['depth_state'], 'stencil_ref': d.get('stencil_ref', 0), 'blend_constant': [0.0, 0.0, 0.0, 0.0],
             'primitive': d['primitive'], 'vertex_count': d['count'] if d['kind'] == 'draw' else None, 'first_vertex': d['first'] if d['kind'] == 'draw' else 0, 'instance_count': d['instances'],
             'base_instance': d['base_instance'], 'base_vertex': d['base_vertex'] if d['kind'] == 'indexed' else 0,
             'index': ({'type': ib['type'], 'buffer': 'index', 'offset': d['index_offset'], 'count': d['count'], 'primitive_restart': d['primitive_restart']} if d['kind'] == 'indexed' else None),
             'indirect': None, 'visibility': None, 'bindings': copy.deepcopy(bindings)}
        draws.append(x)
    vp = sd['viewport']
    prov = copy.deepcopy(PROVENANCE)
    prov['why'] = sd.get('why')
    return {'schema': scenedesc.SCHEMA_ID, 'name': sd['name'], 'provenance': prov, 'creation_order': ['buffers', 'targets', 'pipelines', 'queue'], 'setup': [],
            'targets': {'width': w, 'height': h, 'layers': 1, 'render_target_array_length': None,
                        'color': [{'index': k, 'format': c['format'], 'width': w, 'height': h, 'samples': 1, 'load': c['load'], 'store': c['store'], 'clear': list(c['clear']),
                                   'texture': _texinfo('color%d' % k, c['format'], w, h, ['render_target', 'shader_read']), 'resolve': None, 'level': 0, 'slice': 0, 'depth_plane': 0,
                                   'initial': {'kind': 'undefined', 'value': None}} for k, c in enumerate(t['color'])],
                        'depth': depth, 'stencil': stencil, 'visibility_buffer': None},
            'resources': {'buffers': buffers, 'textures': textures, 'samplers': samplers, 'acceleration_structures': []},
            'shaders': {vs['name']: shader_entry(vs), fs['name']: shader_entry(fs)},
            'raster_states': {'rs0': {'viewports': [{'x': vp['x'], 'y': vp['y'], 'w': vp['w'], 'h': vp['h'], 'znear': vp['znear'], 'zfar': vp['zfar']}],
                                      'scissors': None if sd['scissor'] is None else [dict(sd['scissor'])], 'cull': p['cull'], 'front_face': p['front_face'], 'fill': p['fill'],
                                      'depth_clip': p['depth_clip'], 'depth_bias': None, 'rasterization_enabled': True}},
            'depth_stencil_states': dstates,
            'pipelines': [{'name': 'pso0', 'kind': 'render', 'vs': vs['name'], 'fs': fs['name'], 'tile_function': None, 'vertex_layout': None,
                           'color_attachments': [{'index': k, 'format': c['format'], 'blend': {'enabled': False, 'rgb_op': 'add', 'alpha_op': 'add', 'src_rgb': 'one', 'dst_rgb': 'zero', 'src_alpha': 'one',
                                                                                              'dst_alpha': 'zero'}, 'write_mask': 'rgba'} for k, c in enumerate(t['color'])],
                           'depth_format': None if depth is None else depth['format'], 'stencil_format': None if stencil is None else stencil['format'], 'sample_count': 1, 'alpha_to_coverage': False,
                           'input_primitive_topology': 'unspecified', 'tessellation': None, 'mesh': None, 'threadgroup_size_matches_tile_size': None}],
            'draws': draws, 'after_pass': [], 'notes': []}


def _segments(data):
    """the description's Segment list of a data value (hex -> u8)"""
    out = []
    for s in data:
        k, v = next(iter(s.items()))
        out.append({'u8': list(bytes.fromhex(v))} if k == 'hex' else {k: list(v)})
    return out


# ------------------------------------------------------------------------------------------------ agxgen-scene/1 -> scene description (the dumper)
def _data_of(buf):
    """segments of a description buffer -> data value (kept as the description has them: f32 / u16 / u32 / u8 lists)"""
    out = []
    for s in buf['contents']:
        ks = [k for k, v in s.items() if v is not None]
        if len(ks) != 1 or ks[0] not in ('f32', 'u32', 'u16', 'u8'):
            raise SceneError('buffer %s: segment %s cannot be dumped' % (buf['name'], ks))
        out.append({ks[0]: list(s[ks[0]])})
    return out


def from_desc(desc):
    """see `_from_desc`; every failure to read the description is a SceneError"""
    try:
        return _from_desc(desc)
    except (KeyError, IndexError, TypeError, AttributeError) as e:
        raise SceneError('the description is not representable as a build scene (%s: %s)' % (type(e).__name__, e))


def _from_desc(desc):
    """the build scene of an agxgen-scene/1 description.  The result is checked: to_desc(from_desc(d)) must equal d (name, provenance, shader texts aside); a description with anything the format does not
    carry raises SceneError"""
    if desc.get('schema') != scenedesc.SCHEMA_ID:
        raise SceneError('not an %s description' % scenedesc.SCHEMA_ID)
    t = desc['targets']
    p = desc['pipelines'][0]
    names = []                                                       # depth-stencil state objects in order of first use: the format numbers them (a change of object between draws is a state change)
    for dr in desc['draws']:
        if dr['depth_stencil'] not in names:
            names.append(dr['depth_stencil'])
    rs = desc['raster_states'][desc['draws'][0]['raster']]
    vp = rs['viewports'][0]
    res = {b['name']: b for b in desc['resources']['buffers']}
    sd = {'format': FORMAT, 'version': VERSION, 'name': desc['name'], 'why': desc['provenance'].get('why'),
          'target': {'width': t['width'], 'height': t['height'],
                     'color': [{'format': c['format'], 'load': c['load'], 'store': c['store'], 'clear': list(c['clear'])} for c in t['color']],
                     'depth': None if t['depth'] is None else {k: t['depth'][k] for k in ('format', 'load', 'store', 'clear')}},
          'pipeline': {'vs': p['vs'], 'fs': p['fs'], 'depth_states': [{'compare': desc['depth_stencil_states'][n]['depth_compare'], 'write': desc['depth_stencil_states'][n]['depth_write']} for n in names], 'cull': rs['cull'], 'front_face': rs['front_face'], 'fill': rs['fill'],
                       'depth_clip': rs['depth_clip'], 'blend': 'off', 'write_mask': 'rgba'},
          'viewport': {k: vp[k] for k in ('x', 'y', 'w', 'h', 'znear', 'zfar')},
          'scissor': None if rs['scissors'] is None else dict(rs['scissors'][0]),
          'vertex_buffer': {'slot': 0, 'data': _data_of(res['vertex'])},
          'index_buffer': None, 'texture': None, 'sampler': None, 'draws': []}
    if 'index' in res:
        idx = next((d['index'] for d in desc['draws'] if d['index']), None)
        sd['index_buffer'] = {'type': idx['type'] if idx else 'u16', 'data': _data_of(res['index'])}
    if desc['resources']['textures']:
        tx = desc['resources']['textures'][0]
        sm = desc['resources']['samplers'][0]
        sd['texture'] = {'slot': 0, 'format': tx['format'], 'width': tx['width'], 'height': tx['height'], 'mip_levels': tx['mip_levels'], 'contents': tx['contents']['generator']}
        sd['sampler'] = {'slot': 0, **{k: sm[k] for k in ('min_filter', 'mag_filter', 'mip_filter', 'address_s', 'address_t', 'address_r', 'max_anisotropy', 'lod_min_clamp', 'lod_max_clamp', 'compare',
                                                         'border_color', 'normalized_coordinates')}}
    for d in desc['draws']:
        if d['kind'] == 'draw':
            sd['draws'].append({'kind': 'draw', 'primitive': d['primitive'], 'depth_state': names.index(d['depth_stencil']), 'first': d['first_vertex'], 'count': d['vertex_count'], 'instances': d['instance_count'], 'base_instance': d['base_instance']})
        elif d['kind'] == 'draw_indexed':
            ix = d['index']
            sd['draws'].append({'kind': 'indexed', 'primitive': d['primitive'], 'depth_state': names.index(d['depth_stencil']), 'index_offset': ix['offset'], 'count': ix['count'], 'base_vertex': d['base_vertex'], 'instances': d['instance_count'],
                                'base_instance': d['base_instance'], 'primitive_restart': ix['primitive_restart']})
        else:
            raise SceneError('draw kind %r cannot be dumped' % d['kind'])
    entries = {}
    for key in (p['vs'], p['fs']):
        sh = desc['shaders'][key]
        entries[key] = {'stage': sh['stage'], 'name': key, 'source': sh['source']}
    back = to_desc(validate(sd), entries)
    a, b = copy.deepcopy(desc), back
    for x in (a, b):
        x.pop('provenance')
    ren = {n: 'ds%d' % k for k, n in enumerate(names)}              # state objects are named by the scene: compared by first-use number
    a['depth_stencil_states'] = {ren[n]: a['depth_stencil_states'][n] for n in names}
    for dr in a['draws']:
        dr['depth_stencil'] = ren[dr['depth_stencil']]
    used = {dr['raster'] for dr in a['draws']}
    if len(used) != 1:
        raise SceneError('the draws use different raster state objects: the format has one raster state per pass')
    a['raster_states'] = {'rs0': a['raster_states'][next(iter(used))]}
    for dr in a['draws']:
        dr['raster'] = 'rs0'
    if a != b:
        diff = sorted(k for k in set(a) | set(b) if a.get(k) != b.get(k))
        raise SceneError('the description is not representable as a build scene: differs in %s' % diff)
    return sd


# ------------------------------------------------------------------------------------------------ shader table
class ShaderTable(object):
    """shaders.json: {"format": "agxgen-shaders", "version": 1, "shaders": {key: entry}}, entry = {stage, name (the description's shader function name), source (its text in the description), donor (the
    captured scene whose manifest the set overlays), record (code record file, relative), glsl (the text refrast evaluates, relative, or null), clone (refrast: a vertex function of the corpus to copy, when glsl is
    null), features, loc_map, origin}.  Files are relative to the table's directory"""
    def __init__(self, directory, entries):
        self.directory, self.entries = directory, entries

    @classmethod
    def load(cls, directory):
        with open(os.path.join(directory, 'shaders.json')) as f:
            d = json.load(f)
        if d.get('format') != TABLE_FORMAT or d.get('version') != 1:
            raise SceneError('%s/shaders.json: not an %s/1 table' % (directory, TABLE_FORMAT))
        return cls(directory, d['shaders'])

    def write(self):
        with open(os.path.join(self.directory, 'shaders.json'), 'w') as f:
            json.dump({'format': TABLE_FORMAT, 'version': 1, 'shaders': self.entries}, f, indent=1, sort_keys=True)
            f.write('\n')

    def __getitem__(self, k):
        if k not in self.entries:
            raise SceneError('shader key %r is not in the shader table %s' % (k, self.directory))
        return self.entries[k]

    def read(self, rel):
        with open(os.path.join(self.directory, rel), 'rb') as f:
            return f.read()


def register_evaluators(table, vs_key, fs_key):
    """refrast evaluators for the two shaders of a pipeline (idempotent: the same text registers the same hash)"""
    fe, ve = table[fs_key], table[vs_key]
    s2b.register_fragment_glsl(fe['name'], fe['source'], table.read(fe['glsl']).decode(), fe.get('features') or (), fe.get('loc_map') or {})
    if ve.get('glsl'):
        s2b.register_vertex_glsl(ve['name'], ve['source'], table.read(ve['glsl']).decode())
    elif not ve.get('clone'):                         # a captured vertex function: refrast has it from the corpus under its own name and text
        if not (ve['name'] in RS.REGISTRY and RS.src_hash(ve['source']) in RS.REGISTRY[ve['name']]):
            raise SceneError('vertex shader %r: no GLSL, no clone and no corpus evaluator of that name and text' % ve['name'])
    else:
        h = RS.src_hash(ve['source'])
        if not (ve['name'] in RS.REGISTRY and h in RS.REGISTRY[ve['name']]):
            ent = RS.REGISTRY[ve['clone']][next(iter(RS.REGISTRY[ve['clone']]))]
            RS.vertex(ve['name'], h)(ent.fn)


# ------------------------------------------------------------------------------------------------ build
def build(sd, table, out_dir=None, store=None, notes=None, base=None, bundle=None):
    """build the set of a build scene: -> s1.SetResult (files .rpl .crc .exp .txt .json .rgba .mask under out_dir when given; `.pk.container.to_bytes()` is the .rpl)"""
    import tempfile
    validate(sd)
    p = sd['pipeline']
    ve, fe = table[p['vs']], table[p['fs']]
    if ve['donor'] != fe['donor']:
        raise SceneError('the shaders %r and %r name different donor scenes (%s, %s)' % (p['vs'], p['fs'], ve['donor'], fe['donor']))
    register_evaluators(table, p['vs'], p['fs'])
    store = store or s1.OverlayStore(blobstore.Store().load())
    donor = ve['donor']
    name = sd['name']
    odesc = s2b.description_for(os.path.join(blobstore.SCENES_DIR, donor + '.json'), name, fe['name'], fe['source'], ve['name'] if ve.get('record') else None, ve['source'], 'build scene %s' % name)
    vrec = table.read(ve['record']) if ve.get('record') else store.payload(store.scenes[donor]['items'][store.scenes[donor]['pipelines'][0]['vs_code']]['name'])        # no record file: the donor's own vertex record
    s2b.make_scene(store, donor, name, odesc, table.read(fe['record']), vrec, allow=('texture', 'discard'), provenance='build scene %s' % name)
    props, carried = s1.aliased_props(store)
    desc = to_desc(sd, table.entries)
    d = out_dir or tempfile.mkdtemp(prefix='agxgen-bscene-')
    os.makedirs(d, exist_ok=True)
    return s1.make_set(store, props, desc, d, notes or ['build scene %s' % name], base=base)


def main(argv=None):
    import argparse
    argv = list(sys.argv[1:] if argv is None else argv)
    ap = argparse.ArgumentParser(prog='build-scene')
    ap.add_argument('scene')
    ap.add_argument('out')
    ap.add_argument('--shaders', default=None, help='directory of shaders.json (default: the directory of the scene)')
    ap.add_argument('--pack', default=None, help='build through a program pack (blobpack.py) instead of the blob store')
    a = ap.parse_args(argv)
    with open(a.scene) as f:
        sd = json.load(f)
    table = ShaderTable.load(a.shaders or os.path.dirname(os.path.abspath(a.scene)))
    if a.pack:
        try:
            from . import blobpack
        except ImportError:
            import blobpack
        rpl = blobpack.build_rpl(sd, table, a.pack)
    else:
        import tempfile
        r = build(sd, table, tempfile.mkdtemp(prefix='agxgen-bscene-'))
        rpl = r.pk.container.to_bytes()
    with open(a.out, 'wb') as f:
        f.write(rpl)
    print('%s: %d bytes' % (a.out, len(rpl)))
    return 0


def dump_main(argv=None):
    import argparse
    ap = argparse.ArgumentParser(prog='dump-scene')
    ap.add_argument('desc', help='agxgen-scene/1 description (the .json sidecar of a set)')
    ap.add_argument('out')
    a = ap.parse_args(argv)
    with open(a.desc) as f:
        desc = json.load(f)
    sd = from_desc(desc)
    with open(a.out, 'w') as f:
        f.write(dumps(sd))
    return 0


def dumps(sd):
    return json.dumps(sd, indent=1) + '\n'


if __name__ == '__main__':
    sys.exit(main())

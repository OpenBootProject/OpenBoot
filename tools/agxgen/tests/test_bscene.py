# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""bscene: the build scene format agxgen-buildscene/1 (validation, the dumper's exactness on the corpus scenes of the class, the s3 sets built from their scene descriptions).
The checks on the s3 sets run only when ./scratch/agxgen/s3 holds the generated batch (python3 -m tools.agxgen.s3 build --out ./scratch/agxgen/s3)."""
import copy
import json
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..')))
sys.path.insert(0, HERE)
from tools.agx3c.asm import blackbox as BB  # noqa: E402
from tools.agxgen import blobstore, bscene, scenedesc  # noqa: E402

S3 = './scratch/agxgen/s3'
CLASS_SCENES = ['r_mrt4', 'r_vary', 'r_cull', 'r_dep_d32', 'r_depth_always', 'r_idx16', 'r_idx32', 'r_tex_nearest', 'r_tex_linear', 'r_tex_mip', 'r_tri', 'r_viewport', 'r_scissor', 'r_fmt_bgra8',
                'r_tstrip', 'r_lines', 'r_lstrip']          # LINES.md: strips and lines are in the format (rules.PRIMITIVE_ENUM without points)
have_s3 = os.path.exists(os.path.join(S3, 'shaders.json'))
ok_bb, why_bb = BB.available()


@pytest.fixture(autouse=True, scope='module')
def _registry_restored():
    from tools.agxgen.refrast import shaders as RS
    saved = {n: dict(e) for n, e in RS.REGISTRY.items()}
    yield
    RS.REGISTRY.clear()
    RS.REGISTRY.update(saved)


def sample():
    return {'format': 'agxgen-buildscene', 'version': 1, 'name': 't', 'why': None,
            'target': {'width': 64, 'height': 64, 'color': [{'format': 'rgba8_unorm', 'load': 'clear', 'store': 'store', 'clear': [0.0, 0.0, 0.0, 1.0]}], 'depth': None},
            'pipeline': {'vs': 'a', 'fs': 'b', 'depth_states': [{'compare': 'always', 'write': False}], 'cull': 'none', 'front_face': 'cw', 'fill': 'fill', 'depth_clip': 'clip', 'blend': 'off', 'write_mask': 'rgba'},
            'viewport': {'x': 0.0, 'y': 0.0, 'w': 64.0, 'h': 64.0, 'znear': 0.0, 'zfar': 1.0}, 'scissor': None,
            'vertex_buffer': {'slot': 0, 'data': [{'f32': [0.0] * 36}]}, 'index_buffer': None, 'texture': None, 'sampler': None,
            'draws': [{'kind': 'draw', 'primitive': 'triangles', 'depth_state': 0, 'first': 0, 'count': 3, 'instances': 1, 'base_instance': 0}]}


def test_valid_sample_passes():
    bscene.validate(sample())


@pytest.mark.parametrize('edit,frag', [
    (lambda d: d.update(extra=1), 'unknown key'),
    (lambda d: d.update(version=2), 'version'),
    (lambda d: d['pipeline'].update(blend='alpha'), 'blend'),
    (lambda d: d['target'].update(depth={'format': 'depth32_float', 'load': 'clear', 'store': 'store', 'clear': 1.0}) or d['pipeline']['depth_states'][0].update(compare='less'), None),
    (lambda d: d['pipeline']['depth_states'][0].update(compare='less'), 'depth target'),
    (lambda d: d['draws'][0].update(depth_state=1), 'depth_state'),
    (lambda d: d['draws'][0].update(first=1), 'outside the vertex buffer'),
    (lambda d: d['draws'].append({'kind': 'indexed', 'primitive': 'triangles', 'depth_state': 0, 'index_offset': 0, 'count': 3, 'base_vertex': 0, 'instances': 1, 'base_instance': 0, 'primitive_restart': False}), 'index_buffer'),
    (lambda d: d['vertex_buffer'].update(data=[{'f32': [0.0], 'u16': [1]}]), 'exactly one'),
    (lambda d: d.update(sampler={}), 'texture'),
    (lambda d: d['target']['color'][0].update(format='nope'), 'target.color[0].format'),
    (lambda d: d['target'].update(color=[]), 'list of 1 or 4'),
])
def test_validation_refuses(edit, frag):
    d = sample()
    edit(d)
    if frag is None:                                           # a valid combination: depth target with a depth test
        bscene.validate(d)
        return
    with pytest.raises(bscene.SceneError) as e:
        bscene.validate(d)
    assert frag in str(e.value)


def test_segments():
    assert bscene.segment_bytes([{'hex': '0102'}, {'u16': [3]}, {'u8': [4]}, {'u32': [5]}, {'f32': [1.0]}]) == bytes.fromhex('0102') + b'\x03\x00' + b'\x04' + b'\x05\x00\x00\x00' + b'\x00\x00\x80\x3f'
    with pytest.raises(bscene.SceneError):
        bscene.segment_bytes([{'hex': 'zz'}])


@pytest.mark.parametrize('scene', CLASS_SCENES)
def test_corpus_scenes_of_the_class_dump_exactly(scene):
    """from_desc checks to_desc(from_desc(d)) == d itself; the dump must also survive JSON"""
    desc = json.load(open(os.path.join(os.path.dirname(HERE), 'scenes', scene + '.json')))
    sd = bscene.from_desc(desc)
    assert json.loads(bscene.dumps(sd)) == sd
    bscene.validate(sd)
    entries = {desc['pipelines'][0][k]: {'stage': desc['shaders'][desc['pipelines'][0][k]]['stage'], 'name': desc['pipelines'][0][k], 'source': desc['shaders'][desc['pipelines'][0][k]]['source']} for k in ('vs', 'fs')}
    scenedesc.from_dict(bscene.to_desc(sd, entries))          # the schema validator accepts it


def test_unrepresentable_descriptions_are_refused():
    for scene, frag in (('r_ms4', 'target.color'), ('r_bl_add', 'not representable'), ('r_st_inc_eq', 'not representable'), ('r_points', 'primitive'), ('r_vbuf_x', None)):
        p = os.path.join(os.path.dirname(HERE), 'scenes', scene + '.json')
        if not os.path.exists(p):
            continue
        with pytest.raises(bscene.SceneError):
            bscene.from_desc(json.load(open(p)))


def test_the_description_of_the_format_is_the_builders_input_for_the_class_constants():
    """the class constants of to_desc equal the r_vary / r_dep_d32 / r_tex_nearest descriptions field for field (shader names and provenance aside)"""
    for scene in ('r_vary', 'r_dep_d32', 'r_tex_nearest', 'r_idx16'):
        desc = json.load(open(os.path.join(os.path.dirname(HERE), 'scenes', scene + '.json')))
        sd = bscene.from_desc(desc)
        p = desc['pipelines'][0]
        ent = {p['vs']: {'stage': 'vertex', 'name': p['vs'], 'source': desc['shaders'][p['vs']]['source']}, p['fs']: {'stage': 'fragment', 'name': p['fs'], 'source': desc['shaders'][p['fs']]['source']}}
        back = bscene.to_desc(sd, ent)
        assert back['targets'] == desc['targets'] and back['resources'] == desc['resources'] and back['creation_order'] == desc['creation_order']
        assert back['shaders'] == desc['shaders'] and back['pipelines'] == desc['pipelines']


# ---------------------------------------------------------------- the s3 sets
S3_SETS = ['s3_two_tris_ctl', 's3_two_tris_own', 's3_idx16_ctl', 's3_idx16_own', 's3_depth_a_ctl', 's3_depth_a_own', 's3_depth_b_ctl', 's3_depth_b_own', 's3_tex_ctl', 's3_tex_own']


@pytest.mark.skipif(not (have_s3 and ok_bb), reason='the s3 batch is not generated (or the black box is unavailable)')
class TestS3Sets(object):
    @pytest.fixture(scope='class')
    def table(self):
        return bscene.ShaderTable.load(S3)

    @pytest.mark.parametrize('name', S3_SETS)
    def test_dump_of_the_sidecar_is_the_scene_file(self, name):
        desc = json.load(open(os.path.join(S3, name + '.json')))
        assert bscene.dumps(bscene.from_desc(desc)) == open(os.path.join(S3, name + '.scene.json')).read()

    @pytest.mark.parametrize('name', S3_SETS)
    def test_round_trip_build_of_the_dump_is_the_set_byte_for_byte(self, name, table):
        sd = json.load(open(os.path.join(S3, name + '.scene.json')))
        r = bscene.build(sd, table)
        assert r.pk.container.to_bytes() == open(os.path.join(S3, name + '.rpl'), 'rb').read()

    def test_cli_build_scene(self, tmp_path):
        from tools.agxgen import __main__ as M
        out = str(tmp_path / 'x.rpl')
        assert M.main(['build-scene', os.path.join(S3, 's3_idx16_own.scene.json'), out]) == 0
        assert open(out, 'rb').read() == open(os.path.join(S3, 's3_idx16_own.rpl'), 'rb').read()

    def test_geometry_of_the_batch(self):
        two = json.load(open(os.path.join(S3, 's3_two_tris_own.scene.json')))
        assert [(d['first'], d['count']) for d in two['draws']] == [(0, 3), (3, 3)] and len(bscene.segment_bytes(two['vertex_buffer']['data'])) == 288
        idx = json.load(open(os.path.join(S3, 's3_idx16_own.scene.json')))
        assert idx['index_buffer']['type'] == 'u16' and idx['draws'][0]['kind'] == 'indexed' and idx['draws'][0]['count'] == 6
        a = json.load(open(os.path.join(S3, 's3_depth_a_own.scene.json')))
        b = json.load(open(os.path.join(S3, 's3_depth_b_own.scene.json')))
        assert a['target']['depth']['format'] == 'depth32_float' and a['pipeline']['depth_states'][0] == {'compare': 'less', 'write': True}
        za = [bscene.segment_bytes(a['vertex_buffer']['data'])[i * 48 + 8:i * 48 + 12] for i in (0, 3)]
        zb = [bscene.segment_bytes(b['vertex_buffer']['data'])[i * 48 + 8:i * 48 + 12] for i in (0, 3)]
        assert za[0] == zb[1] and za[1] == zb[0] and za[0] != za[1]        # the same two triangles, the draw order swapped
        tex = json.load(open(os.path.join(S3, 's3_tex_own.scene.json')))
        assert tex['texture']['format'] == 'rgba8_unorm' and tex['sampler']['min_filter'] == 'nearest'


@pytest.mark.skipif(not (have_s3 and ok_bb and os.path.exists('./scratch/agxgen/s2/s2_r6_both_own.rpl')), reason='the s3 batch or the s2 sets are not generated')
@pytest.mark.parametrize('name', ['s2_r6_both_own', 's2_r5_mrt_own'])
def test_the_hardware_passed_s2_sets_rebuild_from_their_scene_description(name):
    """397 (both ours, plain triangle class) and 374 (four targets): the build scene dumped from the set builds the s2 container byte for byte"""
    table = bscene.ShaderTable.load(S3)
    sd = json.load(open(os.path.join(S3, name + '.scene.json')))
    assert len(sd['target']['color']) == (4 if 'mrt' in name else 1)
    assert bscene.build(sd, table).pk.container.to_bytes() == open('./scratch/agxgen/s2/%s.rpl' % name, 'rb').read()

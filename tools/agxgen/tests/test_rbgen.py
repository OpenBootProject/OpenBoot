# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rbgen.py: the generator on the benchmark scenes"""
import os
import sys

import pytest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from tools.agxgen import rb, rbgen, scenedesc   # noqa: E402

have = os.path.isdir(os.path.join(rb.CAPS, 'rb_geo_1m_256')) and os.path.isdir('./scratch/agxgen/blobs')
needs = pytest.mark.skipif(not have, reason='scenes5 capture or the blob store absent')


@pytest.mark.parametrize('name', sorted(rbgen.ROWS))
def test_every_description_is_valid_and_carries_the_program_numbers(name, tmp_path):
    d = rbgen.describe(name)
    p = tmp_path / (name + '.json')
    import json
    p.write_text(json.dumps(d))
    sd = scenedesc.load(str(p))
    kind, w, h, ov, tris, tsize = rbgen.ROWS[name]
    assert (sd.targets.width, sd.targets.height) == (w, h) and d['name'] == name
    if kind == 'fill':
        assert d['draws'][0]['instance_count'] == ov and d['draws'][0]['vertex_count'] == 3 and d['draws'][0]['bindings'] == []
        assert d['pipelines'][0]['color_attachments'][0]['blend']['enabled'] and d['pipelines'][0]['color_attachments'][0]['blend']['dst_rgb'] == 'one'
    if kind in ('geo', 'msaa', 'dpre_a'):
        assert d['draws'][0]['vertex_count'] == tris * 3 and len(d['draws']) == 1
    if kind == 'msaa':
        assert d['targets']['color'][0]['samples'] == 4 and d['targets']['color'][0]['store'] == 'resolve'
    if kind == 'heavy':
        assert sorted(b['kind'] for b in d['draws'][0]['bindings']) == ['sampler', 'texture']


def test_the_shaders_are_the_text_of_the_capture_program():
    src = open('./scratch/a parallel work stream-C-cap/tools/agxcap/obcap_render5.h').read() if os.path.exists('./scratch/a parallel work stream-C-cap/tools/agxcap/obcap_render5.h') else None
    if src is None:
        pytest.skip('capture program source absent')
    for n, t in rbgen.SRC.items():
        flat = ' '.join(src.replace('\n', ' ').split())
        assert ' '.join(t.replace('\n', ' ').split()) in flat, n


@needs
def test_the_generator_covers_the_geometry_scene_and_refuses_msaa_at_1080p(tmp_path):
    out = tmp_path / 'out'
    out.mkdir()
    rb.build('rb_geo_1m_256', str(out), str(out / 'host'))
    res = rbgen.run(['rb_geo_1m_256', 'rb_msaa4_1080p'], str(tmp_path / 'scratch'), str(out))
    g = res['rb_geo_1m_256']
    assert g['status'] == 'GENERATED' and g['gen']['wrong'] == 0 and g['gen']['omitted'] == 0 and g['gen']['dangling'] == 0 and not g['gen']['hold']
    assert os.path.exists(out / 'gen_rb_geo_1m_256.rpl') and open(out / 'gen_rb_geo_1m_256.exp', 'rb').read() == open(out / 'rb_geo_1m_256.exp', 'rb').read()
    m = res['rb_msaa4_1080p']
    assert m['status'] == 'UNSUPPORTED' and any('1920x1080' in r for r in m['reasons'])

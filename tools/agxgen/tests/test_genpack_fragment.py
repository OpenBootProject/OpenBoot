# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""<fragment> / <include fragment=.../>: a block of fields shared by several structs (the per-render-target-count families of agx3_desc.xml)."""
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
import genpack  # noqa: E402

FRAG = '''<t>
  <fragment name="tail">
    <field name="x" start="64" size="32" type="uint" status="P"/>
    <field name="hi" start="96" size="8" type="uint" status="P"/>
    <field name="lo" start="128" size="32" type="uint" status="P"/>
    <address name="split" hi="hi" lo="lo" shift="4" status="P"/>
  </fragment>
  <struct name="A" size="24">
    <field name="a0" start="0" size="64" type="va64" status="P"/>
    <include fragment="tail"/>
    <field name="pad" start="104" size="24" type="hex" status="U"/>
    <field name="pad2" start="160" size="32" type="hex" status="U"/>
  </struct>
  <struct name="B" size="24">
    <field name="b0" start="0" size="32" type="uint" status="P"/>
    <field name="b1" start="32" size="32" type="uint" status="P"/>
    <include fragment="tail"/>
    <field name="pad" start="104" size="24" type="hex" status="U"/>
    <field name="pad2" start="160" size="32" type="hex" status="U"/>
  </struct>
</t>'''

EXPANDED = FRAG.replace('<include fragment="tail"/>', '''<field name="x" start="64" size="32" type="uint" status="P"/>
    <field name="hi" start="96" size="8" type="uint" status="P"/>
    <field name="lo" start="128" size="32" type="uint" status="P"/>
    <address name="split" hi="hi" lo="lo" shift="4" status="P"/>''')


def write(tmp_path, text, name='f.xml'):
    p = tmp_path / name
    p.write_text(text)
    return str(p)


def test_include_equals_hand_expansion(tmp_path):
    a = genpack.load(write(tmp_path, FRAG))
    (tmp_path / 'other').mkdir()
    b = genpack.load(write(tmp_path / 'other', EXPANDED.replace('<fragment name="tail">', '<fragment name="unused">'), 'f.xml'))
    for sn in ('A', 'B'):
        assert a.structs[sn]['fields'] == b.structs[sn]['fields']
    assert [d['name'] for d in a.structs['B']['fields']] == ['b0', 'b1', 'x', 'split', 'pad', 'pad2']
    assert genpack.gen_python(a) == genpack.gen_python(b)


def test_fragment_struct_is_usable(tmp_path):
    m, py, c = genpack.build(write(tmp_path, FRAG))
    assert 'struct agx3_a {' in c and 'struct agx3_b {' in c


@pytest.mark.parametrize('body,msg', [
    ('<fragment name="f"><field name="x" start="0" size="32" type="uint" status="P"/></fragment><fragment name="f"/>', 'duplicate fragment'),
    ('<fragment name="f"><include fragment="g"/></fragment>', 'fragments do not nest'),
    ('<struct name="S" size="4"><include fragment="nope"/></struct>', "unknown fragment 'nope'"),
    ('<fragment name="1bad"/>', 'bad fragment name'),
    ('<fragment name="f"><field name="x" start="0" size="32" type="uint" status="P"/></fragment>'
     '<struct name="S" size="4"><include fragment="f"/><field name="x" start="0" size="32" type="uint" status="P"/></struct>', 'duplicate field name'),
    ('<fragment name="f"><field name="x" start="0" size="32" type="uint" status="P"/></fragment>'
     '<struct name="S" size="4"><include fragment="f" at="4"/></struct>', 'unknown attribute'),
])
def test_fragment_errors(tmp_path, body, msg):
    with pytest.raises(genpack.GenError, match=msg):
        genpack.load(write(tmp_path, '<t>%s</t>' % body))


def test_desc_families_share_their_fragments():
    """the five AttachSetN differ only between the texture-state array and the sampler slots; the head, the sampler block and the tail are the same fields"""
    m = genpack.load(os.path.join(AGXGEN, 'agx3_desc.xml'))
    byname = lambda s: {d['name']: d for d in m.structs[s]['fields']}
    ref = byname('AttachSet1')
    for n in range(5):
        f = byname('AttachSet%d' % n)
        for name in ('tex_list_va', 'second_list_va', 'zero_010', 'sampler_0', 'zero_128', 'sampler_1', 'zero_148', 'unk_160',
                     'target_mask_copy', 'clear_colour', 'zero_1b0', 'unk_1f0', 'zero_250', 'tile_format', 'zero_2e0', 'target_mask_word', 'zero_2f4'):
            assert f[name] == ref[name], (n, name)
        assert m.structs['AttachSet%d' % n]['size'] == 768
    for n in range(5):
        f = byname('StoreSet%d' % n)
        assert f['write_list_va'] == byname('StoreSet1')['write_list_va'] and f['unk_01c'] == byname('StoreSet1')['unk_01c']
        assert m.structs['StoreSet%d' % n]['size'] == 32 + 32 * n
        if n:
            assert f['write_state']['count'] == n

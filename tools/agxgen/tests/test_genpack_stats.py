# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""genpack.py --stats: bits per struct by status P / H / U / zero / gap"""
import os

import pytest

import genpack

AGXGEN = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

XML = '''<t>
  <struct name="In" size="8">
    <field name="a" start="0" size="16" type="uint" status="P"/>
    <field name="h" start="16" size="16" type="uint" status="H"/>
    <field name="unk_32" start="32" size="8" type="hex" status="U"/>
    <field name="zero_40" start="40" size="24" type="hex" status="U"/>
  </struct>
  <struct name="Out" size="28" allow_gaps="true">
    <field name="p" start="0" size="32" type="uint" count="2" status="P"/>
    <field name="n" start="64" type="In" count="2" status="P"/>
    <field name="zero_a" start="192" size="16" type="hex" status="U" count="2"/>
  </struct>
</t>'''


def test_counts_on_a_small_file(tmp_path):
    f = tmp_path / 't.xml'
    f.write_text(XML)
    m = genpack.load(str(f))
    rows = {r[0]: r[1:] for r in genpack.stats(m)}
    assert rows['In'] == (64, 16, 16, 8, 24, 0)
    # Out: 2 x 32 P, 2 x In (16 P, 16 H, 8 U, 24 zero each), 2 x 16 zero_a, 224 bits in all -> 0 gap
    assert rows['Out'] == (224, 64 + 32, 32, 16, 48 + 32, 0)
    lines = genpack.format_stats(m)
    assert lines[0].split() == ['struct', 'bits', 'P', 'H', 'U', 'zero', 'gap']
    assert lines[-1].split() == ['total', '288', '112', '48', '24', '104', '0']


def test_gap_bits_are_counted(tmp_path):
    f = tmp_path / 't.xml'
    f.write_text('<t><struct name="G" size="8" allow_gaps="true"><field name="a" start="0" size="20" type="uint" status="P"/></struct></t>')
    assert genpack.stats(genpack.load(str(f))) == [('G', 64, 20, 0, 0, 0, 44)]


@pytest.mark.parametrize('xml', genpack.ALL_XML)
def test_every_bit_is_counted_once(xml):
    m = genpack.load(os.path.join(AGXGEN, xml))
    for name, bits, p, h, u, z, gap in genpack.stats(m):
        assert p + h + u + z + gap == bits and min(p, h, u, z, gap) >= 0, name
        assert bits == m.structs[name]['size'] * 8


def test_stats_cli_and_imported_struct(capsys):
    assert genpack.main([os.path.join(AGXGEN, 'agx3_desc.xml'), '--stats']) == 0
    out = capsys.readouterr().out.splitlines()
    assert out[0].split()[:2] == ['struct', 'bits'] and out[-1].startswith('total')
    row = next(l for l in out if l.startswith('AttachSet1 '))
    # the nested imported Sampler (40 P + 24 U bits per slot) is counted under its own statuses
    m = genpack.load(os.path.join(AGXGEN, 'agx3_desc.xml'))
    assert int(row.split()[1]) == 6144 and sum(int(x) for x in row.split()[2:]) == 6144
    assert 'Sampler' not in m.structs and 'Sampler' in m.ext_structs


def test_readme_numbers_are_current():
    """README.md quotes the totals of --stats; regenerate the table when an XML file changes"""
    text = open(os.path.join(AGXGEN, 'README.md')).read()
    for xml, struct_name, label in [('agx3_cmd.xml', None, '`agx3_cmd.xml` (stream'), ('agx3_user.xml', None, '`agx3_user.xml` (all structs)'),
                                    ('agx3_user.xml', 'UserBlock', '`agx3_user.xml` `UserBlock` alone'), ('agx3_desc.xml', None, '`agx3_desc.xml` |')]:
        rows = genpack.stats(genpack.load(os.path.join(AGXGEN, xml)))
        if struct_name:
            r = next(r for r in rows if r[0] == struct_name)
            want = [r[2], r[3], r[4], r[5], r[1]]
        else:
            want = [sum(r[i] for r in rows) for i in (2, 3, 4, 5, 1)]
        line = next(l for l in text.splitlines() if l.startswith('| ' + label))
        got = [int(c) for c in line.split('|')[2:-1]]
        assert got == want, (xml, struct_name, got, want)
